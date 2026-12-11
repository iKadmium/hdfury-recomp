// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Submission-time capture: the first piece of the native renderer
 * (docs/RENDERER.md, "Design"). The state a draw is made with is read where
 * the game writes it, not where the walker executes it: each command context
 * the game writes into is decoded as it goes, into a register file of its own
 * (an rsx_dispatch, the same state machine the draw engine uses), and every
 * draw it contains becomes a record of the state it was made with.
 *
 * HDFURY_NATIVE_CAPTURE=verify: capture the draws the PPU's Edge path submits
 * (the Edge builder called with the renderer context 0x772640, not from an
 * RCS stream) and, as the walker executes each one (found by the guest
 * address of its BEGIN_END(0)), compare the record with the walker's state.
 * Every 10 s: draws captured, checked, matched, and the registers, constants
 * and program words that differed. A mismatch is a capture bug; nothing is
 * rendered from the records yet.
 *
 * Decoding follows the context from where it last stopped to its current
 * position, through JUMPs. A CALL is not followed (an RCS segment, written
 * separately): the state it changes is missing here, and the check shows it.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "ppu_recomp.h"
#include "rsx_dispatch.h"

extern uint8_t* vm_base;
extern "C" uint32_t cellGcm_io_to_ea(uint32_t io);                 /* patch 0040 */
extern "C" const rsx_dispatch* rsx_draw_engine_state(void);       /* patch 0040 */
extern "C" unsigned cellGcm_flip_request_count(void);
extern "C" volatile uint32_t g_gcm_begin_end_ea;                   /* patch 0039 */
extern "C" void (*volatile g_rsx_draw_observer)(const void* sf);   /* patch 0039 */
extern "C" void (*volatile g_gcm_method_observer)(uint32_t ea, uint32_t m, uint32_t v);   /* patch 0039 */
extern "C" const uint8_t* volatile g_gcm_method_bits;   /* patch 0043 */

namespace {

uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* The registers a draw's look depends on (method ranges, inclusive-exclusive). */
const uint32_t kRanges[][2] = {
    { 0x0180, 0x0240 },   /* DMA contexts, surface setup */
    { 0x0300, 0x0384 },   /* alpha, blend, stencil, colour mask, shade/logic */
    { 0x0394, 0x03C0 },   /* depth range, line/point state */
    { 0x08E4, 0x08E8 },   /* fragment program */
    { 0x0A00, 0x0A80 },   /* viewport, scissor, depth func/mask/test, poly offset */
    { 0x0B40, 0x0B80 },   /* texture coordinate control */
    { 0x1680, 0x16C0 },   /* vertex array offsets */
    { 0x1740, 0x1780 },   /* vertex array formats */
    { 0x181C, 0x1824 },   /* index array */
    { 0x1830, 0x1840 },   /* cull face, front face, cull enable */
    { 0x1A00, 0x1C00 },   /* texture units */
    { 0x1D60, 0x1D64 },   /* shader control */
    { 0x1D7C, 0x1D80 },
    { 0x1FF0, 0x1FF4 },
};

struct Record {
    uint32_t ctx, end_ea;
    std::vector<uint32_t> regs;                      /* kRanges, in order */
    std::vector<uint8_t> reg_own;                    /* written by this context this frame */
    std::vector<uint8_t> const_own;                  /* likewise, per constant */
    uint32_t constants[RSX_DSP_NUM_CONSTANTS][4];
    uint64_t vp_hash;
    bool vp_own;
    std::chrono::steady_clock::time_point t;
};

uint64_t vp_hash(const rsx_dispatch& d)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < RSX_DSP_VP_WORDS; i++) h = (h ^ d.vp[i]) * 1099511628211ull;
    return h;
}

struct Ctx {
    std::unique_ptr<rsx_dispatch> d;
    uint32_t pos = 0;          /* guest address decoded up to */
    uint32_t packet_ea = 0;    /* the packet being decoded */
    int drew = 0;              /* a draw command since BEGIN_END(prim) */
    /* What this context itself wrote since the frame began (reset at each
     * flip): the state a record answers for. The rest -- surfaces, pass
     * constants -- other contexts set, and the handover takes it from the
     * walker. */
    std::vector<uint8_t> written = std::vector<uint8_t>(RSX_DSP_NUM_REGS);
    std::vector<uint8_t> cwritten = std::vector<uint8_t>(RSX_DSP_NUM_CONSTANTS);
    unsigned flip = ~0u;
    std::vector<std::unique_ptr<Record>> out;
};

std::mutex g_mu;
std::unordered_map<uint32_t, std::unique_ptr<Ctx>> g_ctx;      /* by context struct address */
std::map<uint32_t, std::unique_ptr<Record>> g_pending;         /* by BEGIN_END(0) address */
int g_mode = -1;

/* stats */
unsigned long long g_captured, g_checked, g_matched, g_unmatched_draws, g_decode_lost, g_stale;
unsigned long long g_calls_followed, g_calls_skipped;
thread_local bool t_in_rcs;
std::map<uint32_t, unsigned long long> g_reg_diff;
unsigned long long g_const_diff, g_vp_diff;
std::map<uint32_t, unsigned long long> g_const_idx_diff;
std::chrono::steady_clock::time_point g_t0;

void snap(Ctx& c)
{
    auto r = std::make_unique<Record>();
    r->ctx = 0; r->end_ea = c.packet_ea;
    for (auto& rg : kRanges)
        for (uint32_t m = rg[0]; m < rg[1]; m += 4) {
            r->regs.push_back(rsx_dsp_reg(c.d.get(), m));
            r->reg_own.push_back(c.written[m >> 2]);
        }
    memcpy(r->constants, c.d->constants, sizeof r->constants);
    r->const_own = c.cwritten;
    r->vp_hash = vp_hash(*c.d);
    r->vp_own = false;   /* program words uploaded by this context this frame (the 0x0B80 window) */
    for (uint32_t i = 0; i < 32; i++) r->vp_own |= c.written[(0x0B80u >> 2) + i] != 0;
    r->t = std::chrono::steady_clock::now();
    c.out.push_back(std::move(r));
}

void sink_begin(void* u, const rsx_dispatch*, uint32_t) { static_cast<Ctx*>(u)->drew = 0; }
void sink_draw(void* u, const rsx_dispatch*, uint32_t, uint32_t) { static_cast<Ctx*>(u)->drew = 1; }
void sink_inline(void* u, const rsx_dispatch*, const uint8_t*, uint32_t) { static_cast<Ctx*>(u)->drew = 1; }
void sink_end(void* u, const rsx_dispatch*)
{
    Ctx& c = *static_cast<Ctx*>(u);
    if (c.drew) snap(c);
    c.drew = 0;
}

Ctx& ctx_for(uint32_t gcm)
{
    auto& p = g_ctx[gcm];
    if (!p) {
        p = std::make_unique<Ctx>();
        p->d = std::make_unique<rsx_dispatch>();
        rsx_dispatch_sink s{};
        s.user = p.get();
        s.begin = sink_begin; s.end = sink_end;
        s.draw_arrays = sink_draw; s.draw_index_array = sink_draw; s.inline_array = sink_inline;
        rsx_dispatch_init(p->d.get(), &s);
        /* Registers written before we started watching: take the walker's
         * (read off its thread, so only a starting point). */
        if (const rsx_dispatch* w = rsx_draw_engine_state()) {
            rsx_dispatch_seed_registers(p->d.get(), w->regs, RSX_DSP_NUM_REGS);
            rsx_dispatch_seed_transform_program(p->d.get(), w->vp, RSX_DSP_VP_WORDS);
            rsx_dispatch_seed_transform_constants(p->d.get(), &w->constants[0][0], RSX_DSP_NUM_CONSTANTS * 4);
        }
        p->pos = rd32(gcm + 8);
    }
    return *p;
}

/* Decode what the game wrote into this context since last time. */
void decode(Ctx& c, uint32_t gcm)
{
    const uint32_t cur = rd32(gcm + 8);
    uint32_t pc = c.pos, ret_to = 0;
    const unsigned flip = cellGcm_flip_request_count();
    if (flip != c.flip) {   /* a new frame: what this context owns starts over */
        c.flip = flip;
        std::fill(c.written.begin(), c.written.end(), 0);
        std::fill(c.cwritten.begin(), c.cwritten.end(), 0);
    }
    for (int guard = 0; pc != cur && guard < 200000; guard++) {
        if (!pc || pc >= 0xF0000000u) { g_decode_lost++; break; }
        const uint32_t w = rd32(pc);
        if ((w & 0xE0000003u) == 0x20000000u || (w & 3u) == 1u) {   /* JUMP */
            const uint32_t ea = cellGcm_io_to_ea(w & 0x1FFFFFFCu);
            if (!ea) { g_decode_lost++; break; }
            pc = ea;
            continue;
        }
        if ((w & 3u) == 2u) {   /* CALL: follow it (one level) to its RET */
            const uint32_t ea = cellGcm_io_to_ea(w & 0x1FFFFFFCu);
            static const bool follow = getenv("HDFURY_NATIVE_CAPTURE_CALLS") != nullptr;
            if (follow && ea && !ret_to) { g_calls_followed++; ret_to = pc + 4; pc = ea; continue; }
            g_calls_skipped++;
            pc += 4;
            continue;
        }
        if (w == 0x00020000u) {   /* RET */
            if (ret_to) { pc = ret_to; ret_to = 0; continue; }
            pc += 4;
            continue;
        }
        const uint32_t count = (w >> 18) & 0x7FFu, method = w & 0x1FFCu, subch = (w >> 13) & 7u;
        const bool ninc = (w & 0x40000000u) != 0;
        c.packet_ea = pc;
        if (subch == 0)
            for (uint32_t i = 0; i < count; i++) {
                const uint32_t m = ninc ? method : method + 4 * i;
                if (m >= 0x1F00u && m < 0x1F80u) {   /* constant window: slot = load pointer + word / 4 */
                    const uint32_t slot = rsx_dsp_reg(c.d.get(), 0x1EFCu) + ((m - 0x1F00u) >> 4);
                    if (slot < RSX_DSP_NUM_CONSTANTS) c.cwritten[slot] = 1;
                } else {
                    c.written[(m & 0xFFFCu) >> 2] = 1;
                }
                rsx_dispatch_method(c.d.get(), m, rd32(pc + 4 + 4 * i));
            }
        pc += 4 + 4 * count;
    }
    c.pos = cur;
    for (auto& r : c.out) { r->ctx = gcm; g_pending[r->end_ea] = std::move(r); g_captured++; }
    c.out.clear();
    if (g_pending.size() > 20000) g_pending.erase(g_pending.begin(), std::next(g_pending.begin(), 10000));
}

void report_locked()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - g_t0 < std::chrono::seconds(10)) return;
    g_t0 = now;
    fprintf(stderr, "[native-capture] %llu draws captured, %llu checked by the walker, %llu matched; "
            "%llu walker draws without a record seen, %llu stale; %llu decodes lost\n",
            g_captured, g_checked, g_matched, g_unmatched_draws, g_stale, g_decode_lost);
    fprintf(stderr, "[native-capture] CALLs followed %llu, skipped %llu\n", g_calls_followed, g_calls_skipped);
    if (!g_reg_diff.empty()) {
        fprintf(stderr, "[native-capture] differing registers:");
        for (auto& [m, n] : g_reg_diff) fprintf(stderr, " %04X:%llu", m, n);
        fputc('\n', stderr);
    }
    if (g_const_diff || g_vp_diff) {
        fprintf(stderr, "[native-capture] constants differed in %llu draws, program words in %llu; constants by index:",
                g_const_diff, g_vp_diff);
        int k = 0;
        for (auto& [i, n] : g_const_idx_diff) { if (k++ < 24) fprintf(stderr, " %u:%llu", i, n); }
        fputc('\n', stderr);
    }
}

/* The walker's method observer chain: runs before the draw engine sees each
 * method, so at the draw (sink_end) g_end_ea is the packet with this draw's
 * BEGIN_END(0) -- the key records are filed under. */
void (*g_prev_mobs)(uint32_t, uint32_t, uint32_t);
uint32_t g_end_ea;
void on_walker_method(uint32_t ea, uint32_t m, uint32_t v)
{
    if (g_prev_mobs) g_prev_mobs(ea, m, v);
    if ((m & 0x1FFFCu) == 0x1808u && v == 0) g_end_ea = ea;
}

/* The walker's draw observer chain: called for every draw it executes. */
void (*g_prev_obs)(const void*);
void on_walker_draw(const void* sf)
{
    if (g_prev_obs) g_prev_obs(sf);
    std::unique_ptr<Record> r;
    {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_pending.find(g_end_ea);
        if (it == g_pending.end()) { g_unmatched_draws++; report_locked(); return; }
        r = std::move(it->second);
        g_pending.erase(it);
        /* command memory is reused: a record from an earlier frame at this address is stale */
        if (std::chrono::steady_clock::now() - r->t > std::chrono::milliseconds(150)) { g_stale++; report_locked(); return; }
    }
    const rsx_dispatch* w = rsx_draw_engine_state();
    bool same = true;
    size_t k = 0;
    std::vector<uint32_t> diffs;
    for (auto& rg : kRanges)
        for (uint32_t m = rg[0]; m < rg[1]; m += 4, k++)
            if (r->reg_own[k] && rsx_dsp_reg(w, m) != r->regs[k]) { diffs.push_back(m); same = false; }
    std::vector<uint32_t> cdiff;
    for (uint32_t i = 0; i < RSX_DSP_NUM_CONSTANTS; i++)
        if (r->const_own[i] && memcmp(w->constants[i], r->constants[i], 16)) cdiff.push_back(i);
    const bool vpd = r->vp_own && vp_hash(*w) != r->vp_hash;
    std::lock_guard<std::mutex> l(g_mu);
    g_checked++;
    for (uint32_t m : diffs) g_reg_diff[m]++;
    if (!cdiff.empty()) { g_const_diff++; for (uint32_t i : cdiff) g_const_idx_diff[i]++; same = false; }
    if (vpd) { g_vp_diff++; same = false; }
    if (same) g_matched++;
    report_locked();
}
}  // namespace

extern "C" int hdfury_native_capture_on(void)
{
    if (g_mode < 0) {
        const char* e = getenv("HDFURY_NATIVE_CAPTURE");
        g_mode = e && !strcmp(e, "verify") ? 1 : 0;
        if (g_mode) {
            g_t0 = std::chrono::steady_clock::now();
            g_prev_obs = g_rsx_draw_observer;
            g_rsx_draw_observer = on_walker_draw;
            g_prev_mobs = g_gcm_method_observer;
            g_gcm_method_bits = nullptr;   /* every method */
            g_gcm_method_observer = on_walker_method;
            fprintf(stderr, "[native-capture] verify: PPU Edge draws captured at submission, checked against the walker\n");
        }
    }
    return g_mode;
}

/* live_rcs.cpp: an RCS stream is being interpreted on this thread (1) or not (0). */
extern "C" void hdfury_native_capture_rcs(int in) { t_in_rcs = in != 0; }

/* edge_submit.cpp: the Edge builder returned (R in r3 at its entry). */
extern "C" void hdfury_native_capture_edge(uint32_t R)
{
    if (!hdfury_native_capture_on()) return;
    {   /* which renderer contexts call the builder (first few) */
        static std::mutex m; static std::map<uint32_t, unsigned> seen;
        std::lock_guard<std::mutex> l(m);
        if (seen.size() < 16 && !seen.count(R)) fprintf(stderr, "[native-capture] builder called with R=%08X (gcm ctx %08X)\n", R, rd32(R + 0x154));
        seen[R]++;
    }
    if (t_in_rcs) return;   /* RCS streams: their segment inherits the main stream's state (later) */
    const uint32_t gcm = rd32(R + 0x154);
    if (!gcm || gcm >= 0xF0000000u) return;
    std::lock_guard<std::mutex> l(g_mu);
    Ctx& c = ctx_for(gcm);
    decode(c, gcm);
}
