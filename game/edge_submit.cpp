/*
 * edge_submit.cpp -- the game's Edge geometry submission builder, owned by
 * the port (guest function 0x003A6880; see docs/SPU_JOBS.md).
 *
 * How it is reached: the renderer's per-draw-item dispatch (0x003A620C)
 * switches on the item's type byte (+6); type 5 is Edge geometry and goes
 * through a prelude (0x003A73D4) that picks segment <index> from the item's
 * array (+0x18), tags the pointer with the item's flag byte (+7), and enters
 * the builder with r3 = the renderer context (0x772640), r4 = segment | flags.
 * The builder turns the segment into Edge jobs on the EdgeGeom queues.
 *
 * Here, by default, the port's own builder does it natively: what the job
 * would have written into the command stream is written at submission, with
 * no job, queue or SPU (see "The native builder" below).
 *
 * Diagnostic: what the game's builder is given and produces, per call:
 *
 *   HDFURY_EDGE_SUBMIT_CAP=<file>,<delay s>,<calls>
 *
 * From <delay> s after the first call, the next <calls> calls are serialised
 * and recorded. Record (all big-endian guest bytes copied as they are, header
 * fields host order): u32 'ESUB', u32 seq, u32 r3, u32 r4, u32 lr, u32 njobs,
 * 0x180 bytes from r3, 0x100 bytes from the segment (r4 & ~15), 0x100 bytes
 * from the segment's stream list (segment +0x38), then per new job: u32 queue
 * (0 or 1), u32 descriptor EA, 64 bytes before it (the input DMA list) and
 * its 192 bytes. New jobs = queue command slots that changed during the call
 * (each queue's data + 0x80 .. + 0x4000). Then u32 EA, u32 n and n bytes
 * of the command stream around the holes (0x200 either side, at most 8 KB).
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "ppu_recomp.h"   /* ppu_context, vm_base, func_003A6880 */
#include "edge_light.h"

void func_003A6880_lifted(ppu_context* ctx);
/* native_render.cpp: a job's identity; the marker word to write before its draw, or 0 */
extern "C" uint32_t hdfury_native_record(uint32_t pos_io, uint32_t pos_fmt, uint32_t idx_io, uint32_t nidx,
                                        uint32_t mat_table, uint32_t mat_index, uint32_t variant, uint32_t term_slot);
extern "C" int hdfury_native_gpu_term(void);   /* native_render.cpp: world draws compute the light term */
extern "C" int hdfury_native_records(void);    /* native_render.cpp: jobs drawn from their record, no commands */
extern "C" void hdfury_native_record_arrays(uint32_t mark, uint32_t mask, const uint32_t* words);
extern "C" uint32_t cellGcm_ea_to_io(uint32_t ea);   /* patch 0049 */
extern "C" void hdfury_native_record_light(uint32_t mark, const EdgeLightIn* in);

namespace {
constexpr uint32_t kQueue[2] = { 0x00DBDD00u, 0x00DCDD00u };   /* EdgeGeom workload data */
constexpr uint32_t kQueueSpan = 0x4000u;

std::atomic<unsigned long long> g_calls{0};
int g_state = -1;   /* -1 unread, 0 off, 1 waiting, 2 recording, 3 done */
std::mutex g_mu;
FILE* g_f;
unsigned g_left, g_seq;
double g_delay;
std::chrono::steady_clock::time_point g_t0, g_start;

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

void init()
{
    g_state = 0;
    const char* e = getenv("HDFURY_EDGE_SUBMIT_CAP");
    if (!e || !*e) return;
    char path[512];
    unsigned n = 200;
    const char* c1 = strchr(e, ',');
    size_t len = c1 ? (size_t)(c1 - e) : strlen(e);
    if (len >= sizeof path) len = sizeof path - 1;
    memcpy(path, e, len); path[len] = 0;
    if (c1) {
        g_delay = atof(c1 + 1);
        const char* c2 = strchr(c1 + 1, ',');
        if (c2) n = (unsigned)atoi(c2 + 1);
    }
    g_f = fopen(path, "wb");
    if (!g_f) return;
    g_left = n;
    g_t0 = std::chrono::steady_clock::now();
    g_start = g_t0 + std::chrono::microseconds((long long)(g_delay * 1e6));
    g_state = 1;
    fprintf(stderr, "[edge-submit] capturing %u builder calls to %s after %.0f s\n", n, path, g_delay);
}

void put(const void* p, size_t n) { fwrite(p, 1, n, g_f); }
void put32(uint32_t v) { put(&v, 4); }

void capture(ppu_context* ctx)
{
    const uint32_t r3 = (uint32_t)ctx->gpr[3], r4 = (uint32_t)ctx->gpr[4], lr = (uint32_t)ctx->lr;
    const uint32_t seg = r4 & ~15u;
    static std::vector<uint8_t> before[2];
    for (int q = 0; q < 2; q++) before[q].assign(vm_base + kQueue[q], vm_base + kQueue[q] + kQueueSpan);
    std::vector<uint8_t> in(0x180 + 0x100 + 0x100, 0);
    memcpy(in.data(), vm_base + r3, 0x180);
    if (seg) {
        memcpy(in.data() + 0x180, vm_base + seg, 0x100);
        const uint32_t list = be32(vm_base + seg + 0x38);
        if (list && list < 0xF0000000u) memcpy(in.data() + 0x280, vm_base + list, 0x100);
    }
    func_003A6880_lifted(ctx);
    struct Job { uint32_t q, ea; };
    std::vector<Job> jobs;
    for (int q = 0; q < 2; q++) {
        const uint8_t* now = vm_base + kQueue[q];
        for (uint32_t o = 0x80; o + 8 <= kQueueSpan; o += 8)
            if (memcmp(now + o, before[q].data() + o, 8) != 0 && be32(now + o) == 0x00C00001u)
                jobs.push_back({ (uint32_t)q, be32(now + o + 4) });
    }
    put32(0x42555345u); put32(g_seq++); put32(r3); put32(r4); put32(lr); put32((uint32_t)jobs.size());
    put(in.data(), in.size());
    uint32_t lo = ~0u, hi = 0;
    for (const Job& j : jobs) {
        put32(j.q); put32(j.ea);
        uint8_t d[256] = {};
        if (j.ea >= 0x40 && j.ea < 0xF0000000u) memcpy(d, vm_base + j.ea - 0x40, 256);
        put(d, 256);
        const uint32_t hole = be32(d + 0x84);
        if (hole >= 0x40000000u && hole < 0x50000000u) { lo = hole < lo ? hole : lo; hi = hole > hi ? hole : hi; }
    }
    /* the command stream around the holes, as the builder left it:
     * u32 start EA, u32 bytes, bytes (from 0x200 before the first hole to
     * 0x200 after the last, at most 8 KB) */
    if (hi) {
        const uint32_t a = lo - 0x200, n = hi + 0x200 - a > 0x2000 ? 0x2000 : hi + 0x200 - a;
        put32(a); put32(n); put(vm_base + a, n);
    } else { put32(0); put32(0); }
}
/* The capture path: false if not capturing (the caller runs the builder). */
bool capture_call(ppu_context* ctx)
{
    if (g_state == 0 || g_state == 3) return false;
    std::unique_lock<std::mutex> lock(g_mu);
    if (g_state < 0) init();
    if (g_state == 1 && std::chrono::steady_clock::now() >= g_start) {
        g_state = 2;
        fprintf(stderr, "[edge-submit] %llu builder calls so far; recording\n", g_calls.load());
    }
    if (g_state != 2) return false;
    capture(ctx);
    if (--g_left == 0) {
        g_state = 3;
        fclose(g_f);
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
        fprintf(stderr, "[edge-submit] capture done: %u calls; %llu builder calls in %.1f s\n", g_seq, g_calls.load(), s);
    }
    return true;
}

/* ---- The native builder ---------------------------------------------------
 *
 * What the game's builder does (reconstructed from its code; see
 * docs/SPU_JOBS.md), with R the renderer context, S the segment, f its tag:
 *
 * 1. For each entry of the segment's attribute list (S+0x38: count byte, then
 *    8-byte entries at +4: u32 ID, u8 "Edge supplies it", u8 stride, u8 size
 *    << 4 | type, u8 offset), find the vertex input whose bound ID matches
 *    (R+0xF0 + 4k, k = 0..15). If one does, set its format: 0x1740 + 4k <-
 *    stride << 8 | size << 4 | type.
 * 2. For each job j (S+0x30 of them; header H = S+0x34 + 128 j): for each
 *    bound attribute Edge does not supply, its offset: 0x1680 + 4k <-
 *    (H+0x78 + attribute offset) | 0x80000000 (main memory).
 * 3. With Edge on (R+4 bit 12), reserve a hole of H[1] * 16 bytes in the
 *    stream and queue a job to fill it; with it off, draw the job's index
 *    list directly (H+0x74, H+0xA indices, u16).
 *
 * Natively, step 3 writes what the job would have put in the hole: the light
 * term (an array computed here, or a constant), then the indexed draw of the
 * game's own index list.
 *
 *   HDFURY_EDGE_SUBMIT=1       native (the default: no hole, no job, no SPU)
 *   HDFURY_EDGE_SUBMIT=0       the game's builder (Edge jobs on the SPU)
 *   HDFURY_EDGE_SUBMIT=verify  the game's builder runs; the stream it writes
 *                              is compared with the native one, and each
 *                              hole's native contents with what the job puts
 *                              there (game/edge_inventory.cpp reports it)
 */
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

inline uint32_t rd32(uint32_t ea) { return be32(vm_base + ea); }
inline uint32_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 8 | p[1]; }
inline uint32_t rd8(uint32_t ea) { return vm_base[ea]; }
inline float rdf(uint32_t ea) { const uint32_t u = rd32(ea); float f; memcpy(&f, &u, 4); return f; }
inline void wr32(uint32_t ea, uint32_t v) { uint8_t* p = vm_base + ea; p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

constexpr uint32_t kTermId = 0x868F8229u;

struct Bound { uint32_t slot, off; bool edge; };

/* The parts of the builder's inputs native code needs. */
struct Call {
    uint32_t R, S, gcm;
    bool edge_on, world;
    uint32_t njobs, headers;
    uint32_t fmt_slot[16], fmt_word[16]; unsigned nfmt;   /* step 1, in order */
    Bound bound[16]; unsigned nbound;
};

void read_call(const ppu_context* ctx, Call& c)
{
    c.R = (uint32_t)ctx->gpr[3];
    const uint32_t r4 = (uint32_t)ctx->gpr[4];
    c.S = r4 & ~15u;
    c.world = (r4 & 15u) == 2;
    c.gcm = rd32(c.R + 0x154);
    c.edge_on = (rd32(c.R + 4) >> 12) & 1;
    c.njobs = rd32(c.S + 0x30);
    c.headers = rd32(c.S + 0x34);
    c.nfmt = c.nbound = 0;
    const uint32_t L = rd32(c.S + 0x38), n = rd8(L);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t e = L + 4 + 8 * i, id = rd32(e);
        int k = -1;
        for (int s = 0; s < 16; s++) if (rd32(c.R + 0xF0 + 4 * s) == id) { k = s; break; }
        if (k < 0 || c.nbound >= 16) continue;
        const uint32_t fmt = rd8(e + 6);
        c.fmt_slot[c.nfmt] = (uint32_t)k;
        c.fmt_word[c.nfmt++] = rd8(e + 5) << 8 | (fmt >> 4) << 4 | (fmt & 15);
        c.bound[c.nbound++] = { (uint32_t)k, rd8(e + 7), rd8(e + 4) != 0 };
        if (rd8(e + 4) != 0) {   /* the attribute Edge computes (the light term): its id, once each (diagnostic) */
            static const bool say = getenv("HDFURY_EDGE_TERM_LOG") != nullptr;
            static std::atomic<uint32_t> seen[8];
            if (say) {
                bool known = false;
                for (auto& x : seen) { uint32_t v = x.load(); if (v == id) { known = true; break; } if (v == 0 && x.compare_exchange_strong(v, id)) break; }
                if (!known) fprintf(stderr, "[edge] light term attribute id %08x (slot %d)\n", id, k);
            }
        }
    }
}

/* What the job would put in job j's hole: n words into w, and the term bytes
 * (if any) at *term. */
struct HoleOut { uint32_t w[96]; unsigned n; uint32_t term_ea, term_bytes; int term_slot; EdgeLightIn in; bool have_in; };
std::atomic<unsigned long long> g_no_slot{0};

void hole_words(const Call& c, uint32_t H, HoleOut& o)
{
    o.n = 0; o.term_ea = o.term_bytes = 0; o.term_slot = -1; o.have_in = false;
    const uint32_t lea = rd32(c.R + 0x14C), ln = rd32(c.R + 0x150);
    if (lea) {
        int slot = -1;
        for (int k = 0; k < 16; k++) if (rd32(c.R + 0xF0 + 4 * k) == kTermId) { slot = k; break; }
        if (slot < 0) g_no_slot++;
        else {
            o.term_slot = slot;
            const uint32_t nv = rd16(H + 8);
            EdgeLightIn in{};
            in.light_ea = lea; in.light_n = ln; in.nv = nv;
            in.stride = rd8(rd32(c.S + 0x38) + 9);
            in.world = c.world;
            for (int a = 0; a < 3; a++) { in.scale[a] = rdf(c.S + 0x20 + 4 * a); in.offset[a] = rdf(c.S + 0x10 + 4 * a); }
            if (c.world) {
                /* the instance's 4x4 (the block the builder copies for the
                 * job): translation in the last row, so Edge's rows are its
                 * columns */
                const uint32_t m = rd32(rd32(c.R + 0xD8) + 32 * rd32(c.R + 0xB8) + 0x18);
                for (int r = 0; r < 3; r++) for (int k = 0; k < 4; k++) in.M[r][k] = rdf(m + 16 * k + 4 * r);
            }
            in.verts = vm_base + rd32(H + 0x18);
            o.in = in; o.have_in = true;
            static thread_local std::vector<uint8_t> tb;
            tb.resize((size_t)nv * 4 + 16);
            uint32_t tio = 0, tea = 0;
            /* native world draws compute the term in their vertex shader: the
             * CPU's is only the engine's fallback, the constant (unlit) */
            static const bool gpu = hdfury_native_gpu_term() != 0;
            if (!gpu && nv && hdfury_edge_light(in, tb.data()) && (tea = hdfury_edge_term_alloc(nv * 4, &tio)) != 0) {
                memcpy(vm_base + tea, tb.data(), (size_t)nv * 4);
                o.term_ea = tea; o.term_bytes = nv * 4;
                o.w[o.n++] = (1u << 18) | (0x1740u + 4u * (uint32_t)slot); o.w[o.n++] = 0x444;
                o.w[o.n++] = (1u << 18) | (0x1680u + 4u * (uint32_t)slot); o.w[o.n++] = 0x80000000u | tio;
            } else {
                o.w[o.n++] = (1u << 18) | (0x1740u + 4u * (uint32_t)slot); o.w[o.n++] = 0;
                o.w[o.n++] = (4u << 18) | (0x1C00u + 16u * (uint32_t)slot);
                o.w[o.n++] = 0x3F800000u; o.w[o.n++] = 0x3F800000u; o.w[o.n++] = 0x3F800000u; o.w[o.n++] = 0;
            }
        }
    }
    const uint32_t ni = rd16(H + 0xA);
    o.w[o.n++] = (1u << 18) | 0x1714u; o.w[o.n++] = 0;
    o.w[o.n++] = (2u << 18) | 0x181Cu; o.w[o.n++] = rd32(H + 0x74); o.w[o.n++] = 0x11;
    o.w[o.n++] = (1u << 18) | 0x1808u; o.w[o.n++] = 5;
    const uint32_t nargs = (ni + 255) / 256;
    if (o.n + nargs + 3 > sizeof o.w / 4) { o.n = 0; return; }   /* > ~20k indices: not seen */
    o.w[o.n++] = 0x40000000u | (nargs << 18) | 0x1824u;
    for (uint32_t a = 0; a < nargs; a++) {
        const uint32_t first = a * 256, cnt = ni - first < 256 ? ni - first : 256;
        o.w[o.n++] = ((cnt - 1) << 24) | first;
    }
    o.w[o.n++] = (1u << 18) | 0x1808u; o.w[o.n++] = 0;
}

/* Writing to the game's command stream (a CellGcmContextData at gcm:
 * +4 end, +8 current) as its own helpers do: if n words do not fit, the
 * context's callback makes room (or fails). */
uint32_t reserve(ppu_context* ctx, uint32_t gcm, uint32_t n)
{
    uint32_t cur = rd32(gcm + 8);
    if (cur + 4 * n > rd32(gcm + 4)) {
        const uint64_t r3 = ctx->gpr[3], r4 = ctx->gpr[4], lr = ctx->lr;
        ctx->gpr[3] = gcm; ctx->gpr[4] = n;
        ctx->lr = 0x003A7250;   /* the builder's own return address after its call */
        func_0045E7E0(ctx);
        while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
        const bool ok = (ctx->gpr[3] & 0xFF) == 0;
        ctx->gpr[3] = r3; ctx->gpr[4] = r4; ctx->lr = lr;
        if (!ok) return 0;
        cur = rd32(gcm + 8);
    }
    wr32(gcm + 8, cur + 4 * n);
    return cur;
}

std::atomic<unsigned long long> g_native_calls{0}, g_native_jobs{0}, g_native_fail{0};
}  // namespace
/* live_rcs.cpp: two words into the game's command stream (0: no room). */
extern "C" int hdfury_gcm_put2(ppu_context* ctx, uint32_t gcm, uint32_t w0, uint32_t w1)
{
    const uint32_t p = reserve(ctx, gcm, 2);
    if (!p) return 0;
    wr32(p, w0); wr32(p + 4, w1);
    return 1;
}
namespace {

/* The part of a draw's class the segment decides (native_render.cpp): its
 * vertex attribute formats, and the renderer's mode bit 0x2000 (RCS op 2B). */
uint32_t layout_variant(const Call& c)
{
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < c.nfmt; i++) h = (h ^ (c.fmt_slot[i] << 16 ^ c.fmt_word[i])) * 16777619u;
    for (unsigned b = 0; b < c.nbound; b++) h = (h ^ (c.bound[b].slot << 8 | (c.bound[b].edge ? 1u : 0u))) * 16777619u;
    return h ^ (rd32(c.R + 4) & 0x2000u);
}

/* The vertex attribute Edge supplies (its per-vertex light term), 0xFF if none. */
uint32_t term_slot(const Call& c)
{
    for (unsigned b = 0; b < c.nbound; b++) if (c.bound[b].edge) return c.bound[b].slot;
    return 0xFFu;
}

/* A job as a record with no commands (HDFURY_NATIVE_RECORDS): a 'D' marker
 * the native renderer draws the job at, then a JUMP over the job's commands
 * as they would otherwise be (its array offsets, its 'N' marker, the draw):
 * the fallback, which the renderer turns on by clearing the JUMP when it
 * declines. Only for a job whose light term the renderer computes (or that
 * has none): the walker never sees the term's commands. false: not done,
 * nothing written. */
std::atomic<unsigned long long> g_rec_jobs{0}, g_rec_plain{0};
bool build_record(ppu_context* ctx, const Call& c, uint32_t H, uint32_t base, HoleOut& o, bool gpu)
{
    hole_words(c, H, o);
    if (!o.n) return false;
    if (term_slot(c) != 0xFFu && !(o.have_in && gpu)) { g_rec_plain++; return false; }
    uint32_t pos_io = 0, pos_fmt = 0;
    for (unsigned b = 0; b < c.nbound; b++)
        if (c.bound[b].slot == 0 && !c.bound[b].edge) pos_io = base + c.bound[b].off;
    for (unsigned i = 0; i < c.nfmt; i++)
        if (c.fmt_slot[i] == 0) pos_fmt = c.fmt_word[i];
    const uint32_t mark = pos_io && pos_fmt ? hdfury_native_record(pos_io, pos_fmt, rd32(H + 0x74), rd16(H + 0xA), rd32(c.R + 0xC4), rd32(c.R + 0xCC), layout_variant(c), term_slot(c)) : 0;
    if (!mark) { g_rec_plain++; return false; }
    if (o.have_in) hdfury_native_record_light(mark, &o.in);
    unsigned nb = 0;
    uint32_t amask = 0, arr[16] = {};
    for (unsigned b = 0; b < c.nbound; b++)
        if (!c.bound[b].edge) { nb++; amask |= 1u << c.bound[b].slot; arr[c.bound[b].slot] = (base + c.bound[b].off) | 0x80000000u; }
    hdfury_native_record_arrays(mark, amask, arr);
    const uint32_t total = 3 + 2 * nb + 2 + o.n;
    const uint32_t p = reserve(ctx, c.gcm, total);
    if (!p) { g_native_fail++; return true; }
    const uint32_t io = cellGcm_ea_to_io(p);
    uint32_t q = p;
    auto put = [&](uint32_t w) { wr32(q, w); q += 4; };
    if (io != 0xFFFFFFFFu && io + 4 * total < 0x20000000u) {
        put((1u << 18) | 0x0100u); put(0x44000000u | (mark & 0xFFFFFFu));
        put(0x20000000u | (io + 4 * total));   /* JUMP: over the fallback */
        g_rec_jobs++;
    } else {
        put(0); put(0); put(0);   /* no IO offset to jump to: the commands only */
        g_rec_plain++;
    }
    for (unsigned b = 0; b < c.nbound; b++)
        if (!c.bound[b].edge) { put((1u << 18) | (0x1680u + 4u * c.bound[b].slot)); put((base + c.bound[b].off) | 0x80000000u); }
    put((1u << 18) | 0x0100u); put(mark);
    for (unsigned i = 0; i < o.n; i++) put(o.w[i]);
    g_native_jobs++;
    return true;
}

void build_native(ppu_context* ctx, const Call& c)
{
    for (unsigned i = 0; i < c.nfmt; i++) {
        const uint32_t p = reserve(ctx, c.gcm, 2);
        if (!p) { g_native_fail++; return; }
        wr32(p, (1u << 18) | (0x1740u + 4u * c.fmt_slot[i])); wr32(p + 4, c.fmt_word[i]);
    }
    HoleOut o;
    static const bool records = hdfury_native_records() != 0;
    static const bool gpu = hdfury_native_gpu_term() != 0;
    for (uint32_t j = 0; j < c.njobs; j++) {
        const uint32_t H = c.headers + 128 * j, base = rd32(H + 0x78);
        if (records && build_record(ctx, c, H, base, o, gpu)) continue;
        for (unsigned b = 0; b < c.nbound; b++) {
            if (c.bound[b].edge) continue;
            const uint32_t p = reserve(ctx, c.gcm, 2);
            if (!p) { g_native_fail++; return; }
            wr32(p, (1u << 18) | (0x1680u + 4u * c.bound[b].slot)); wr32(p + 4, (base + c.bound[b].off) | 0x80000000u);
        }
        hole_words(c, H, o);
        if (!o.n) { g_native_fail++; continue; }
        {   /* native_render.cpp (HDFURY_NATIVE): the job's identity, and a marker before its draw */
            uint32_t pos_io = 0, pos_fmt = 0;
            for (unsigned b = 0; b < c.nbound; b++)
                if (c.bound[b].slot == 0 && !c.bound[b].edge) pos_io = base + c.bound[b].off;
            for (unsigned i = 0; i < c.nfmt; i++)
                if (c.fmt_slot[i] == 0) pos_fmt = c.fmt_word[i];
            const uint32_t mark = pos_io && pos_fmt ? hdfury_native_record(pos_io, pos_fmt, rd32(H + 0x74), rd16(H + 0xA), rd32(c.R + 0xC4), rd32(c.R + 0xCC), layout_variant(c), term_slot(c)) : 0;
            if (mark && o.have_in) hdfury_native_record_light(mark, &o.in);
            if (mark) {
                const uint32_t q = reserve(ctx, c.gcm, 2);
                if (!q) { g_native_fail++; return; }
                wr32(q, (1u << 18) | 0x0100u); wr32(q + 4, mark);
            }
        }
        const uint32_t p = reserve(ctx, c.gcm, o.n);
        if (!p) { g_native_fail++; return; }
        for (unsigned i = 0; i < o.n; i++) wr32(p + 4 * i, o.w[i]);
        g_native_jobs++;
    }
    g_native_calls++;
}

/* ---- verify ---- */
struct Pred { uint32_t w[96]; unsigned n; uint32_t term_ea, term_bytes; int term_slot; Call c; uint32_t H; };
std::mutex g_pred_mu;
std::unordered_map<uint32_t, Pred> g_pred;
std::atomic<unsigned long long> g_v_calls{0}, g_v_skip{0}, g_v_stream_ok{0}, g_v_stream_bad{0},
    g_v_holes{0}, g_v_same{0}, g_v_words{0}, g_v_term{0}, g_v_term_near{0}, g_v_missing{0}, g_v_term_now{0};
std::atomic<int> g_v_logs{0};
std::chrono::steady_clock::time_point g_v_last = std::chrono::steady_clock::now();

void verify_report()
{
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_pred_mu);
    if (now - g_v_last < std::chrono::seconds(5)) return;
    g_v_last = now;
    fprintf(stderr, "[edge-submit] verify: %llu calls (%llu skipped), stream %llu same %llu differ; holes %llu checked: %llu same, words differ %llu, term differs %llu (within 1: %llu, same when recomputed at job time: %llu), no prediction %llu; no term slot %llu\n",
            g_v_calls.load(), g_v_skip.load(), g_v_stream_ok.load(), g_v_stream_bad.load(), g_v_holes.load(), g_v_same.load(),
            g_v_words.load(), g_v_term.load(), g_v_term_near.load(), g_v_term_now.load(), g_v_missing.load(), g_no_slot.load());
}

void build_verify(ppu_context* ctx, const Call& c)
{
    const uint32_t cur0 = rd32(c.gcm + 8);
    func_003A6880_lifted(ctx);
    const uint32_t cur1 = rd32(c.gcm + 8);
    g_v_calls++;
    if (!c.edge_on || cur1 < cur0 || cur1 - cur0 > 0x10000) { g_v_skip++; verify_report(); return; }
    uint32_t pos = cur0;
    bool ok = true;
    auto expect = [&](uint32_t v) {
        if (!ok) return;
        if (pos + 4 > cur1 || rd32(pos) != v) {
            if (g_v_logs.fetch_add(1) < 10)
                fprintf(stderr, "[edge-submit] stream differs at 0x%08X (+0x%X): game 0x%08X, native 0x%08X\n", pos, pos - cur0, pos + 4 <= cur1 ? rd32(pos) : 0, v);
            ok = false;
        }
        pos += 4;
    };
    for (unsigned i = 0; i < c.nfmt; i++) { expect((1u << 18) | (0x1740u + 4u * c.fmt_slot[i])); expect(c.fmt_word[i]); }
    for (uint32_t j = 0; j < c.njobs && ok; j++) {
        const uint32_t H = c.headers + 128 * j, base = rd32(H + 0x78);
        for (unsigned b = 0; b < c.nbound; b++) {
            if (c.bound[b].edge) continue;
            expect((1u << 18) | (0x1680u + 4u * c.bound[b].slot)); expect((base + c.bound[b].off) | 0x80000000u);
        }
        while (ok && (pos & 15) && pos < cur1 && rd32(pos) == 0) pos += 4;
        if (!ok || (rd32(pos) & 0xE0000003u) != 0x20000000u) { ok = false; break; }
        HoleOut o;
        hole_words(c, H, o);
        {
            std::lock_guard<std::mutex> lock(g_pred_mu);
            if (g_pred.size() > 200000) g_pred.clear();
            Pred& p = g_pred[pos];
            memcpy(p.w, o.w, sizeof p.w); p.n = o.n; p.term_ea = o.term_ea; p.term_bytes = o.term_bytes; p.term_slot = o.term_slot;
            p.c = c; p.H = H;
        }
        pos += rd8(H + 1) * 16;
    }
    if (ok && pos != cur1) ok = false;
    (ok ? g_v_stream_ok : g_v_stream_bad)++;
    verify_report();
}

int g_mode = -1;   /* 0 lifted, 1 native, 2 verify */
}  // namespace

void hdfury_edge_submit_check(uint32_t hole, const uint32_t* w, unsigned n, const uint8_t* term, uint32_t term_bytes)
{
    if (g_mode != 2) return;
    Pred p;
    {
        std::lock_guard<std::mutex> lock(g_pred_mu);
        auto it = g_pred.find(hole);
        if (it == g_pred.end()) { g_v_missing++; return; }
        p = it->second;
        g_pred.erase(it);
    }
    g_v_holes++;
    bool words = p.n == n;
    for (unsigned i = 0; words && i < n; i++) {
        /* the term array's offset: a different place in the ring, by design */
        if (i == 3 && p.term_ea && p.w[1] == 0x444) continue;
        if (p.w[i] != w[i]) words = false;
    }
    bool tsame = true, tnear = true;
    if ((term != nullptr) != (p.term_ea != 0) || (term && term_bytes != p.term_bytes)) tsame = tnear = false;
    else if (term) {
        const uint8_t* q = vm_base + p.term_ea;
        for (uint32_t i = 0; i < term_bytes; i++)
            if (q[i] != term[i]) { tsame = false; if (abs((int)q[i] - (int)term[i]) > 1) tnear = false; }
    }
    if (!words) {
        g_v_words++;
        if (g_v_logs.fetch_add(1) < 10) {
            fprintf(stderr, "[edge-submit] hole 0x%08X differs: job", hole);
            for (unsigned i = 0; i < n && i < 16; i++) fprintf(stderr, " %08X", w[i]);
            fprintf(stderr, "\n[edge-submit]                native");
            for (unsigned i = 0; i < p.n && i < 16; i++) fprintf(stderr, " %08X", p.w[i]);
            fprintf(stderr, "\n");
        }
    }
    if (!tsame) {
        g_v_term++; if (tnear) g_v_term_near++;
        /* the same inputs, read now (when the job runs): did they change since submission? */
        HoleOut o;
        hole_words(p.c, p.H, o);
        if (term && o.term_ea && o.term_bytes == term_bytes && !memcmp(vm_base + o.term_ea, term, term_bytes)) g_v_term_now++;
    }
    if (words && tsame) g_v_same++;
}

namespace {
void edge_submit(ppu_context* ctx)
{
    if (capture_call(ctx)) return;
    if (g_mode < 0) {
        const char* e = getenv("HDFURY_EDGE_SUBMIT");
        const int m = !e ? 1 : !strcmp(e, "verify") ? 2 : atoi(e) ? 1 : 0;   /* native by default */
        g_mode = m;
        if (m) fprintf(stderr, "[edge-submit] %s\n", m == 1 ? "native: Edge draws written at submission, no jobs" : "verify: native builder checked against the game's");
    }
    if (g_mode == 0) { func_003A6880_lifted(ctx); return; }
    Call c;
    read_call(ctx, c);
    if (g_mode == 2) { build_verify(ctx, c); return; }
    if (!c.edge_on) { func_003A6880_lifted(ctx); return; }
    build_native(ctx, c);
    if (g_native_calls.load(std::memory_order_relaxed) & 255) return;   /* the clock now and then, not every call */
    static std::atomic<long long> last{0};
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    long long l = last.load();
    if (now - l >= 5 && last.compare_exchange_strong(l, now))
        fprintf(stderr, "[edge-submit] native: %llu calls, %llu draws, %llu failed\n", g_native_calls.load(), g_native_jobs.load(), g_native_fail.load());
}
}  // namespace

/* frame_map.cpp (HDFURY_FRAMEMAP): the call, and the commands it wrote. */
extern "C" void hdfury_framemap_edge_call(ppu_context* ctx, int done);
/* native_capture.cpp (HDFURY_NATIVE_CAPTURE): what the context holds now. */
extern "C" void hdfury_native_capture_edge(uint32_t R);
void (func_003A6880)(ppu_context* ctx)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t R = (uint32_t)ctx->gpr[3];
    hdfury_framemap_edge_call(ctx, 0);
    edge_submit(ctx);
    hdfury_framemap_edge_call(ctx, 1);
    hdfury_native_capture_edge(R);
}
