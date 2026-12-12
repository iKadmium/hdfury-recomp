/*
 * live_rcs.cpp -- the renderer's "draw this list on the SPU" path (guest
 * 0x003A8190), owned by the port (docs/SPU_JOBS.md, LiveRcsBlackBox).
 *
 * The stream is interpreted here, at submission, instead of queueing a
 * LiveRcsBlackBox job (see "The native interpreter" below); HDFURY_RCS_NATIVE=0
 * sends it to the SPU as the game does. Diagnostics: HDFURY_RCS_LOG=<n> logs the first n
 * calls' arguments, HDFURY_RCS_DUMP=<file> 4 KB of each one's stream,
 * HDFURY_RCS_CAP=<file>,<delay>,<n> what the job writes for n streams, and
 * with HDFURY_RCS_SHADOW=1 also what the native interpreter writes for them
 * (out-of-tree comparator: out/raw/rcscmp2.py).
 */
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ppu_recomp.h"

struct spu_context;
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_get_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t);

void func_003A8190_lifted(ppu_context* ctx);

namespace {
std::atomic<int> g_log{-1};
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
}  // namespace


/* ---- HDFURY_RCS_CAP=<file>,<delay s>,<n>: what the job makes of a stream ----
 * From <delay> s after the first call, the next <n> calls are recorded: the
 * stream (4 KB), the renderer context (0x160 bytes), the temporary gcm
 * context's segment as it was at submission, and every byte the SPU PUTs
 * into the segment afterwards (with a mask). Written 3 s after the last.
 * Record: 'RCSC', u32 list, R, segment begin, end (host order); stream 4096;
 * R 0x160; segment before 0x8000; segment written 0x8000; mask 0x8000. */
namespace {
constexpr uint32_t kSeg = 0x8000;
struct Cap { uint32_t list, R, begin, end; std::vector<uint8_t> stream, rctx, before, after, mask, shadow, puts; };
std::mutex g_cap_mu;
std::vector<Cap*> g_caps;
int g_cap_state = -1;   /* -1 unread, 0 off, 1 waiting, 2 recording, 3 done */
unsigned g_cap_n;
std::string g_cap_path;
std::chrono::steady_clock::time_point g_cap_start;
void (*g_prev_put)(spu_context*, uint32_t, const uint8_t*, uint32_t);
void (*g_prev_get)(spu_context*, uint32_t, const uint8_t*, uint32_t);
thread_local Cap* t_cap = nullptr;   /* the capture this SPU thread's current job is working on */

/* A job's first GET of a captured stream ties the thread to that capture;
 * its next job's descriptor GET (into LS 0xC00) unties it. */
void cap_get(spu_context* c, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (g_cap_state == 2 || g_cap_state == 3) {
        std::lock_guard<std::mutex> lock(g_cap_mu);
        Cap* hit = nullptr;
        for (Cap* k : g_caps)   /* streams are packed: the one starting closest below this chunk's end */
            if (ea + size > (k->list & ~127u) && ea < k->list + 4096 && (!hit || k->list > hit->list) && k->list < ea + size) hit = k;
        if (hit) t_cap = hit;
        else if (size == 96 || size == 192) t_cap = nullptr;   /* a job descriptor: the next job */
    }
    if (g_prev_get) g_prev_get(c, ea, ls, size);
}

void cap_put(spu_context* c, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (g_cap_state == 2 || g_cap_state == 3) {
        std::lock_guard<std::mutex> lock(g_cap_mu);
        Cap* k = t_cap;
        if (k && ea >= 0x40000000u && ea < 0x50000000u) {   /* u32 ea, u32 size, bytes */
            const size_t o = k->puts.size();
            k->puts.resize(o + 8 + size);
            memcpy(k->puts.data() + o, &ea, 4); memcpy(k->puts.data() + o + 4, &size, 4);
            memcpy(k->puts.data() + o + 8, ls, size);
        }
        if (k && ea >= k->begin && ea < k->begin + kSeg) {
            const uint32_t o = ea - k->begin, n = o + size > kSeg ? kSeg - o : size;
            memcpy(k->after.data() + o, ls, n);
            memset(k->mask.data() + o, 1, n);
        }
    }
    if (g_prev_put) g_prev_put(c, ea, ls, size);
}

void cap_flush()
{
    std::lock_guard<std::mutex> lock(g_cap_mu);
    FILE* f = fopen(g_cap_path.c_str(), "wb");
    if (!f) return;
    for (Cap* k : g_caps) {
        const uint32_t h[5] = { 0x43534352u, k->list, k->R, k->begin, k->end };
        fwrite(h, 4, 5, f);
        fwrite(k->stream.data(), 1, 4096, f); fwrite(k->rctx.data(), 1, 0x160, f);
        fwrite(k->before.data(), 1, kSeg, f); fwrite(k->after.data(), 1, kSeg, f); fwrite(k->mask.data(), 1, kSeg, f);
        const uint32_t ns = (uint32_t)k->shadow.size();
        fwrite(&ns, 4, 1, f); if (ns) fwrite(k->shadow.data(), 1, ns, f);
        const uint32_t np = (uint32_t)k->puts.size();
        fwrite(&np, 4, 1, f); if (np) fwrite(k->puts.data(), 1, np, f);
    }
    fclose(f);
    fprintf(stderr, "[rcs] captured %zu streams -> %s\n", g_caps.size(), g_cap_path.c_str());
}

Cap* cap_call(const ppu_context* ctx)
{
    if (g_cap_state == 0 || g_cap_state == 3) return nullptr;
    std::lock_guard<std::mutex> lock(g_cap_mu);
    if (g_cap_state < 0) {
        g_cap_state = 0;
        const char* e = getenv("HDFURY_RCS_CAP");
        if (!e) return nullptr;
        std::string v(e);
        const size_t a = v.find(','), b = a == std::string::npos ? a : v.find(',', a + 1);
        if (b == std::string::npos) return nullptr;
        g_cap_path = v.substr(0, a);
        g_cap_start = std::chrono::steady_clock::now() + std::chrono::milliseconds((long long)(atof(v.c_str() + a + 1) * 1000));
        g_cap_n = (unsigned)atoi(v.c_str() + b + 1);
        g_prev_put = g_spu_put_observer; g_spu_put_observer = cap_put;
        /* Native Edge installs its own GET observer on its first job and
         * forwards to g_audio_get_hook: hook there, and forward to it from
         * the observer until something else takes it. */
        g_prev_get = g_audio_get_hook; g_audio_get_hook = cap_get;
        if (!g_spu_get_observer) g_spu_get_observer = [](spu_context* c, uint32_t ea, const uint8_t* ls, uint32_t n) { if (auto h = g_audio_get_hook) h(c, ea, ls, n); };
        g_cap_state = 1;
    }
    if (g_cap_state == 1 && std::chrono::steady_clock::now() >= g_cap_start) g_cap_state = 2;
    if (g_cap_state != 2) return nullptr;
    const uint32_t R = (uint32_t)ctx->gpr[5], g = rd32(R + 0x154);
    Cap* k = new Cap;
    k->list = (uint32_t)ctx->gpr[4]; k->R = R; k->begin = rd32(g + 8); k->end = rd32(g + 4);
    k->stream.assign(vm_base + k->list, vm_base + k->list + 4096);
    k->rctx.assign(vm_base + R, vm_base + R + 0x160);
    k->before.assign(vm_base + k->begin, vm_base + k->begin + kSeg);
    k->after.assign(kSeg, 0); k->mask.assign(kSeg, 0);
    g_caps.push_back(k);
    if (g_caps.size() >= g_cap_n) {
        g_cap_state = 3;
        std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(3)); cap_flush(); }).detach();
    }
    return k;
}
}  // namespace

/* ---- The native interpreter (default; HDFURY_RCS_NATIVE=0 off) ---------------
 * The stream is a recording of the renderer's calls on its context R (see
 * docs/SPU_JOBS.md). As the job does, it runs on a private copy of R and of
 * its palette (R+0xD8, R+0xDC entries of 32 bytes); the copy's +0x154 is the
 * segment's gcm context, which the engine swapped in before this call. The
 * state opcodes are writes to the copy; 1C and 1D are the game's own
 * 0x3A5F58 and 0x3A5EE8; 30 is the (native) Edge builder; 01 closes the
 * segment with a RET (the main stream CALLs it). A stream with any other
 * opcode goes to the SPU as before. */
extern "C" uint32_t sys_memory_host_allocate(uint32_t size);
/* frame_map.cpp (HDFURY_FRAMEMAP) */
extern "C" void hdfury_framemap_rcs_begin(ppu_context* ctx);
extern "C" void hdfury_framemap_rcs_draw(uint32_t Rc, uint32_t x);
extern "C" void hdfury_framemap_rcs_end(unsigned ops);
extern "C" void hdfury_framemap_rcs_range(uint32_t lo, uint32_t hi, uint32_t site);
extern "C" void hdfury_native_capture_rcs(int in);   /* native_capture.cpp */
extern "C" void hdfury_resolve_rcs(uint32_t Rc);      /* native_resolve.cpp */
extern "C" void hdfury_resolve_rcs_done(void);
extern "C" void hdfury_resolve_rs(uint32_t Rc);
extern "C" void hdfury_resolve_stream(void);
extern "C" void hdfury_resolve_material(uint32_t Rc, int after);
extern "C" int hdfury_resolve_native(void);
extern "C" void hdfury_resolve_output(uint32_t begin, uint32_t end);
extern "C" uint32_t hdfury_resolve_mark(int last);
extern "C" int hdfury_resolve_call(int op, uint32_t Rc, uint32_t toc);
extern "C" void hdfury_resolve_call_after(int op, uint32_t Rc, uint32_t toc, uint32_t out_begin, uint32_t out_end);
extern "C" void hdfury_resolve_game_ns(int op, uint64_t ns);   /* native_resolve.cpp: what the game's own calls cost */
extern "C" uint32_t hdfury_resolve_stream_mark(int end);
extern "C" int hdfury_gcm_put2(ppu_context* ctx, uint32_t gcm, uint32_t w0, uint32_t w1);   /* edge_submit.cpp */
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
namespace {
constexpr uint32_t kScratch = 0x40000;   /* R copy, shadow context, palette; shadow buffer from 0x20000 */
thread_local uint32_t t_scratch = 0;
std::atomic<unsigned long long> g_nat_streams{0}, g_nat_ops{0}, g_nat_fallback{0}, g_nat_fail{0};
std::atomic<int> g_nat_mode{-1};
std::atomic<long long> g_nat_last{0};

void wr32(uint32_t ea, uint32_t v) { uint8_t* p = vm_base + ea; p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

int op_len(uint32_t op)
{
    switch (op) {
    case 0x1C: case 0x1D: return 0;
    case 0x11: case 0x12: case 0x1B: case 0x2B: case 0x30: return 1;
    case 0x13: case 0x15: case 0x2D: return 2;
    case 0x16: case 0x17: return 3;
    default: return -1;
    }
}

void call_guest(ppu_context* ctx, void (*fn)(ppu_context*), uint32_t r3, uint32_t r4)
{
    const uint64_t lr = ctx->lr;
    ctx->gpr[3] = r3; ctx->gpr[4] = r4;
    ctx->lr = 0x003A82A0;   /* a return address inside 0x3A8190 */
    fn(ctx);
    while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
    ctx->lr = lr;
}

/* RET at the segment's current position, through the context (as the game's
 * helpers do: if it does not fit, the context's callback makes room). */
bool put_ret(ppu_context* ctx, uint32_t gcm)
{
    uint32_t cur = rd32(gcm + 8);
    if (cur + 4 > rd32(gcm + 4)) {
        const uint64_t lr = ctx->lr;
        ctx->gpr[3] = gcm; ctx->gpr[4] = 1; ctx->lr = 0x003A82A0;
        func_0045E7E0(ctx);
        while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
        ctx->lr = lr;
        if (ctx->gpr[3] & 0xFF) return false;
        cur = rd32(gcm + 8);
    }
    wr32(cur, 0x00020000u);
    wr32(gcm + 8, cur + 4);
    return true;
}

/* true if the stream was interpreted here */
bool rcs_native(ppu_context* ctx, std::vector<uint8_t>* shadow = nullptr)
{
    int m = g_nat_mode.load(std::memory_order_relaxed);
    if (m < 0) {
        const char* e = getenv("HDFURY_RCS_NATIVE");
        m = !(e && *e == '0');
        g_nat_mode.store(m);
        if (m) fprintf(stderr, "[rcs] native: render command streams interpreted at submission\n");
    }
    if (!m && !shadow) return false;
    const uint32_t list = (uint32_t)ctx->gpr[4], R = (uint32_t)ctx->gpr[5];
    /* every opcode known, and the stream ends */
    uint32_t i = 0, n = 0, last_draw = 0;
    for (;; n++) {
        const uint32_t op = rd32(list + 4 * i);
        if (op == 1) break;
        if (op == 0x30) last_draw = i + 1;
        const int len = op_len(op);
        if (len < 0 || n > 20000) { g_nat_fallback++; return false; }
        i += 1 + (uint32_t)len;
    }
    if (!t_scratch) t_scratch = sys_memory_host_allocate(kScratch);
    const uint32_t ndraw = rd32(R + 0xDC);
    if (!t_scratch || 0x200 + ndraw * 32 > kScratch) { g_nat_fallback++; return false; }
    const uint32_t Rc = t_scratch, pal = t_scratch + 0x200;
    memcpy(vm_base + Rc, vm_base + R, 0x160);
    memcpy(vm_base + pal, vm_base + rd32(R + 0xD8), (size_t)ndraw * 32);
    wr32(Rc + 0xD8, pal);
    const uint32_t sctx = t_scratch + 0x180, sbuf = t_scratch + 0x20000;
    if (shadow) {   /* write into a private buffer instead of the segment (no callback: it just ends) */
        wr32(sctx, sbuf); wr32(sctx + 4, sbuf + 0x1FFFC); wr32(sctx + 8, sbuf); wr32(sctx + 12, 0);
        wr32(Rc + 0x154, sctx);
    }
    auto flags = [&](uint32_t set) { wr32(Rc + 4, rd32(Rc + 4) | set); };
    /* HDFURY_RESOLVE=native (native_resolve.cpp): the material and render
     * state a draw of this stream uses reach the walker from the game's data,
     * so the game's commands for them go to the scratch buffer instead -- the
     * game's code still runs (its own bookkeeping, the fragment program's
     * copy), and what the resolver does not yet model is taken from there.
     * Only before a draw: state written after the last one stays in the
     * stream for whatever follows. */
    const bool redirect = !shadow && hdfury_resolve_native();
    auto timed = [&](void (*fn)(ppu_context*), int op) {
        const auto t0 = std::chrono::steady_clock::now();
        call_guest(ctx, fn, Rc, op == 0x30 ? 0 : 0);
        if (!shadow) hdfury_resolve_game_ns(op, (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    };
    auto call_state = [&](void (*fn)(ppu_context*), uint32_t at) {
        const int op = fn == func_003A5F58 ? 0x1C : 0x1D;
        static const int only = getenv("HDFURY_RESOLVE_OPS") ? (int)strtol(getenv("HDFURY_RESOLVE_OPS"), nullptr, 16) : 0;   /* diagnostics: one opcode only */
        const bool this_op = !only || (only == 0x1C) == (fn == func_003A5F58);
        if (!redirect || at >= last_draw || !this_op) { timed(fn, op); return; }
        const uint32_t toc = (uint32_t)ctx->gpr[2];
        {   /* natively (native_resolve.cpp), when it can */
            const auto t0 = std::chrono::steady_clock::now();
            const int done = hdfury_resolve_call(op, Rc, toc);
            if (done) { hdfury_resolve_game_ns(op | 0x100, (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()); return; }
        }
        const uint32_t real = rd32(Rc + 0x154);
        wr32(sctx, sbuf); wr32(sctx + 4, sbuf + 0x1FFFC); wr32(sctx + 8, sbuf); wr32(sctx + 12, 0);
        wr32(Rc + 0x154, sctx);
        timed(fn, op);
        wr32(Rc + 0x154, real);
        hdfury_resolve_output(sbuf, rd32(sctx + 8));
        hdfury_resolve_call_after(op, Rc, toc, sbuf, rd32(sctx + 8));
    };
    if (!shadow) { hdfury_framemap_rcs_begin(ctx); hdfury_resolve_stream(); }
    hdfury_native_capture_rcs(1);
    const uint32_t site_lr = (uint32_t)ctx->lr, seg_start = rd32(rd32(Rc + 0x154) + 8);
    if (!shadow)   /* native_resolve.cpp (HDFURY_RESOLVE=mirror): where the stream starts, for the walker */
        if (const uint32_t m = hdfury_resolve_stream_mark(0)) hdfury_gcm_put2(ctx, rd32(Rc + 0x154), (1u << 18) | 0x0100u, m);
    i = 0;
    for (;;) {
        const uint32_t op = rd32(list + 4 * i);
        const uint32_t a = rd32(list + 4 * i + 4), b = rd32(list + 4 * i + 8), c = rd32(list + 4 * i + 12);
        if (op == 1) break;
        switch (op) {
        case 0x13: wr32(Rc + 0xC4, a); wr32(Rc + 0xC8, b); wr32(Rc + 0xEC, 0); flags(0x1F0000); break;
        case 0x11: if (rd32(Rc + 0xD0) != a) flags(0x10000); wr32(Rc + 0xD0, a); break;
        case 0x12: if (rd32(Rc + 0xD4) != a) flags(0x10000); wr32(Rc + 0xD4, a); break;
        case 0x16: wr32(pal + 32 * a + 24, b); wr32(pal + 32 * a + 28, c); flags(0xC0000); break;
        case 0x17: wr32(pal + 32 * a + 24, b); wr32(pal + 32 * a + 28, c); flags(0x40000); break;
        case 0x15: wr32(pal + 32 * a + 28, b); flags(0x100000); break;
        case 0x1B: if (rd32(Rc + 0xCC) != a) flags(0x1F0000); wr32(Rc + 0xCC, a); break;
        case 0x2D: wr32(Rc + 0x14C, a); wr32(Rc + 0x150, b); break;
        case 0x2B: wr32(Rc + 4, a ? (rd32(Rc + 4) | 0x2000u) : (rd32(Rc + 4) & ~0x2000u)); break;
        case 0x1C: if (!shadow) hdfury_resolve_material(Rc, 0);
                   call_state(func_003A5F58, i + 1);
                   if (!shadow) hdfury_resolve_material(Rc, 1);
                   break;
        case 0x1D: if (!shadow) hdfury_resolve_rs(Rc);
                   call_state(func_003A5EE8, i + 1); break;
        case 0x30: if (!shadow) { hdfury_framemap_rcs_draw(Rc, a); hdfury_resolve_rcs(Rc); }
                   if (redirect)   /* the draw's state, where the game's commands for it would have been: before the Edge builder's */
                       if (const uint32_t m = hdfury_resolve_mark(i + 1 == last_draw)) hdfury_gcm_put2(ctx, rd32(Rc + 0x154), (1u << 18) | 0x0100u, m);
                   call_guest(ctx, func_003A6880, Rc, a);
                   if (!shadow) hdfury_resolve_rcs_done();
                   break;
        }
        g_nat_ops++;
        i += 1 + (uint32_t)op_len(op);
    }
    hdfury_native_capture_rcs(0);
    if (!shadow) hdfury_framemap_rcs_end(n);
    if (!shadow)   /* ... and where it ends */
        if (const uint32_t m = hdfury_resolve_stream_mark(1)) hdfury_gcm_put2(ctx, rd32(Rc + 0x154), (1u << 18) | 0x0100u, m);
    if (!put_ret(ctx, rd32(Rc + 0x154))) g_nat_fail++;
    if (!shadow) {   /* where the stream's commands went (a segment switch mid-stream: to its end) */
        const uint32_t g = rd32(Rc + 0x154);
        const uint32_t stop = rd32(g + 8);
        hdfury_framemap_rcs_range(seg_start, stop >= seg_start ? stop : rd32(g + 4), site_lr);
    }
    if (shadow) {   /* the commands in order: follow jumps (IO offset + 0x40000000) to the RET */
        shadow->clear();
        uint32_t pc = sbuf;
        for (int guard = 0; guard < 200000; guard++) {
            const uint32_t w = rd32(pc);
            if ((w & 0xE0000003u) == 0x20000000u) { pc = (w & 0x1FFFFFFCu) + 0x40000000u; continue; }
            const uint32_t n = (w & 3u) || w == 0x00020000u || w == 0 ? 0 : (w >> 18) & 0x7FF;
            const size_t o = shadow->size();
            shadow->resize(o + 4 + 4 * n);
            memcpy(shadow->data() + o, vm_base + pc, 4 + 4 * n);
            if (w == 0x00020000u) break;
            pc += 4 + 4 * n;
        }
        return false;
    }
    g_nat_streams++;
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    long long l = g_nat_last.load();
    if (now - l >= 5 && g_nat_last.compare_exchange_strong(l, now))
        fprintf(stderr, "[rcs] native: %llu streams (%llu ops), %llu to the SPU (unknown opcode), %llu failed\n",
                g_nat_streams.load(), g_nat_ops.load(), g_nat_fallback.load(), g_nat_fail.load());
    return true;
}
}  // namespace

void (func_003A8190)(ppu_context* ctx)
{
    if (Cap* k = cap_call(ctx)) {
        static const bool sh = getenv("HDFURY_RCS_SHADOW") != nullptr;
        if (sh) {   /* the shadow run calls game functions: keep the arguments for the real call */
            uint64_t args[8];
            for (int r = 0; r < 8; r++) args[r] = ctx->gpr[3 + r];
            std::vector<uint8_t> v; rcs_native(ctx, &v);
            for (int r = 0; r < 8; r++) ctx->gpr[3 + r] = args[r];
            std::lock_guard<std::mutex> lock(g_cap_mu); k->shadow = std::move(v);
        }
    }
    if (rcs_native(ctx)) return;
    int left = g_log.load(std::memory_order_relaxed);
    if (left < 0) { const char* e = getenv("HDFURY_RCS_LOG"); g_log.compare_exchange_strong(left, e ? atoi(e) : 0); left = g_log.load(); }
    if (left > 0 && g_log.fetch_sub(1) > 0) {
        const uint32_t list = (uint32_t)ctx->gpr[4], R = (uint32_t)ctx->gpr[5];
        fprintf(stderr, "[rcs] r3=%08X list=%08X R=%08X r6=%08X r7=%08X lr=%08X R+0x154=%08X\n",
                (uint32_t)ctx->gpr[3], list, R, (uint32_t)ctx->gpr[6], (uint32_t)ctx->gpr[7], (uint32_t)ctx->lr, R ? rd32(R + 0x154) : 0);
        if (list && list < 0xF0000000u) {
            fprintf(stderr, "[rcs]   list:");
            for (int i = 0; i < 24; i++) fprintf(stderr, " %08X", rd32(list + 4 * i));
            fprintf(stderr, "\n");
        }
        static FILE* df = [] { const char* e = getenv("HDFURY_RCS_DUMP"); return e ? fopen(e, "wb") : nullptr; }();
        if (df && list && list < 0xF0000000u) {   /* u32 list EA, then 4 KB of the stream as it is (big-endian) */
            fwrite(&list, 4, 1, df); fwrite(vm_base + list, 1, 4096, df); fflush(df);
        }
        const uint32_t g = R ? rd32(R + 0x154) : 0;
        if (g && g < 0xF0000000u) fprintf(stderr, "[rcs]   gcm ctx: begin %08X end %08X cur %08X cb %08X\n", rd32(g), rd32(g + 4), rd32(g + 8), rd32(g + 12));
    }
    func_003A8190_lifted(ctx);
}
