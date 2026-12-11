// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A map of the game's frame from the PPU side (HDFURY_FRAMEMAP=1): what the
 * renderer submits, by which path, with which materials and meshes. The
 * groundwork for a native renderer: how much of a frame the render command
 * streams (RCS, live_rcs.cpp) cover, how many materials and Edge segments
 * there are, and what else draws.
 *
 * Every 10 s, per second of that window: RCS streams and their Edge draws by
 * submitting call site (with the two guest callers above it), Edge builder
 * calls outside RCS, direct draws (0x460D38) by caller, and the RSX draws the
 * draw engine saw. Then the running catalogue: distinct materials (the
 * material table at R+0xC4 with the index at R+0xCC, at each Edge draw) and
 * distinct Edge segments drawn.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

#include "ppu_recomp.h"

extern uint8_t* vm_base;
extern "C" unsigned rsx_draw_engine_guest_draws(void);
extern "C" void (*volatile g_rsx_draw_observer)(const void* sf);   /* patch 0039 */

namespace {
std::mutex g_mu;
int g_on = -1;
struct Site { unsigned long long streams = 0, draws = 0, ops = 0; };
std::map<std::tuple<uint32_t, uint32_t, uint32_t>, Site> g_sites;   /* (call site, caller, caller's caller) */
std::map<uint32_t, unsigned long long> g_direct;                    /* calls to the counted writers */
std::map<std::pair<uint32_t, uint32_t>, unsigned long long> g_direct_by;   /* (writer, caller) */
unsigned long long g_edge_outside = 0;
std::map<std::pair<uint32_t, uint32_t>, unsigned long long> g_materials;   /* (table, index) -> Edge draws */
std::set<uint32_t> g_segments;
std::set<uint64_t> g_vps, g_fps;                       /* distinct vertex / fragment programs */
std::set<std::pair<uint64_t, uint64_t>> g_pairs;       /* (vertex, fragment) bound together */
std::map<uint32_t, std::set<std::pair<uint32_t, uint32_t>>> g_site_materials;   /* call site -> materials */
thread_local bool t_in_rcs = false;
thread_local std::tuple<uint32_t, uint32_t, uint32_t> t_site;
std::chrono::steady_clock::time_point g_t0;

void report_passes_locked();
void on_draw(const void* p);
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
/* A 64-bit stack slot's low word (the game's addresses are 32-bit). */
uint32_t rd64lo(uint32_t ea) { return ea && ea < 0xF0000000u ? rd32(ea + 4) : 0; }

void report_locked()
{
    const auto now = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(now - g_t0).count();
    if (secs < 10) return;
    fprintf(stderr, "[framemap] ---- %.0f s: the last frame had %u RSX draws (guest programs)\n", secs,
            rsx_draw_engine_guest_draws());
    for (auto& [k, s] : g_sites)
        fprintf(stderr, "[framemap] rcs site %08X <- %08X <- %08X: %.1f streams/s, %.0f Edge draws/s, %.0f ops/s, %zu materials\n",
                std::get<0>(k), std::get<1>(k), std::get<2>(k), s.streams / secs, s.draws / secs, s.ops / secs,
                g_site_materials[std::get<0>(k)].size());
    fprintf(stderr, "[framemap] Edge builder calls outside RCS: %.0f/s\n", g_edge_outside / secs);
    for (auto& [f, n] : g_direct) {
        fprintf(stderr, "[framemap] %08X (%s): %.0f/s; from", f,
                f == 0x460D38u ? "set fragment program" : f == 0x461238u ? "indexed draw" :
                f == 0x4613D0u ? "draw arrays" : "begin/end draw", n / secs);
        for (auto& [k, m] : g_direct_by) if (k.first == f && m / secs >= 1) fprintf(stderr, " %08X:%.0f", k.second, m / secs);
        fputc('\n', stderr);
    }
    fprintf(stderr, "[framemap] catalogue so far: %zu materials, %zu Edge segments; shaders: %zu vertex programs, "
            "%zu fragment programs (by structure), %zu pairs\n", g_materials.size(), g_segments.size(),
            g_vps.size(), g_fps.size(), g_pairs.size());
    report_passes_locked();
    g_sites.clear(); g_direct.clear(); g_direct_by.clear(); g_edge_outside = 0;
    g_t0 = now;
}
}  // namespace

extern "C" int hdfury_framemap_on(void)
{
    if (g_on < 0) {
        g_on = getenv("HDFURY_FRAMEMAP") ? 1 : 0;
        if (g_on) { g_t0 = std::chrono::steady_clock::now(); g_rsx_draw_observer = on_draw; fprintf(stderr, "[framemap] on\n"); }
    }
    return g_on;
}

/* ---- passes: which targets each site's draws render into ----------------
 * live_rcs registers the guest range each stream's commands went to; the
 * draw engine's observer (patch 0039) reports every draw's surface, and the
 * walker the address of its BEGIN_END. A draw inside a registered range came
 * from that stream's site; any other from "other" (PPU Edge calls, direct
 * draws). Per frame (flip to flip) the sequence of targets in order, with
 * where their draws came from: the passes. */
extern "C" volatile uint32_t g_gcm_begin_end_ea;
extern "C" void (*volatile g_rsx_draw_observer)(const void* sf);
extern "C" unsigned cellGcm_flip_request_count(void);
namespace {
/* Registered command ranges: lo -> (hi, site). Command memory is reused
 * frame after frame, so a new range replaces every older one it overlaps. */
std::mutex g_rmu;
std::map<uint32_t, std::pair<uint32_t, uint32_t>> g_ranges;
struct Surf {
    uint32_t color_format, depth_format, raster_type, clip_x, clip_y, clip_w, clip_h;
    uint32_t color_offset[4], color_pitch[4], color_location[4], color_target;
    uint32_t zeta_offset, zeta_pitch, zeta_location, antialias, aa_sx, aa_sy;
};
struct PassRun { uint32_t color, zeta, w, h, fmt, aa; std::map<uint32_t, unsigned> by_site; unsigned draws = 0; };
std::vector<PassRun> g_frame, g_last_frame;
unsigned g_frame_flip = ~0u;

uint32_t site_of(uint32_t ea)
{
    std::lock_guard<std::mutex> l(g_rmu);
    auto it = g_ranges.upper_bound(ea);
    if (it == g_ranges.begin()) return 0;
    --it;
    return ea < it->second.first ? it->second.second : 0;
}

void on_draw(const void* p)
{
    const Surf& s = *(const Surf*)p;
    const unsigned flip = cellGcm_flip_request_count();
    const uint32_t site = site_of(g_gcm_begin_end_ea);
    std::lock_guard<std::mutex> l(g_mu);
    if (flip != g_frame_flip) {
        if (!g_frame.empty()) g_last_frame.swap(g_frame);
        g_frame.clear();
        g_frame_flip = flip;
    }
    const uint32_t color = s.color_target ? s.color_offset[0] | s.color_location[0] << 31 : 0xFFFFFFFFu;
    const uint32_t zeta = s.zeta_offset | s.zeta_location << 31;
    if (g_frame.empty() || g_frame.back().color != color || g_frame.back().zeta != zeta ||
        g_frame.back().w != s.clip_w || g_frame.back().h != s.clip_h) {
        PassRun r; r.color = color; r.zeta = zeta; r.w = s.clip_w; r.h = s.clip_h; r.fmt = s.color_format; r.aa = s.antialias;
        g_frame.push_back(r);
    }
    g_frame.back().draws++;
    g_frame.back().by_site[site]++;
}

void report_passes_locked()
{
    fprintf(stderr, "[framemap] a frame's passes (target runs in order; draws by source site, 0 = not RCS):\n");
    for (const PassRun& r : g_last_frame) {
        fprintf(stderr, "[framemap]   colour %08X fmt %X  depth %08X  %ux%u aa %u: %u draws;", r.color, r.fmt, r.zeta, r.w, r.h, r.aa, r.draws);
        for (auto& [site, n] : r.by_site) fprintf(stderr, " %08X:%u", site, n);
        fputc('\n', stderr);
    }
}
}  // namespace

extern "C" void hdfury_framemap_rcs_range(uint32_t lo, uint32_t hi, uint32_t site)
{
    if (!hdfury_framemap_on() || hi <= lo) return;
    std::lock_guard<std::mutex> l(g_rmu);
    auto it = g_ranges.lower_bound(lo);
    if (it != g_ranges.begin()) {   /* one starting below lo may reach into it */
        auto p = std::prev(it);
        if (p->second.first > lo) it = p;
    }
    while (it != g_ranges.end() && it->first < hi) it = g_ranges.erase(it);
    g_ranges[lo] = { hi, site };
}

/* live_rcs.cpp: a stream begins (ctx at the entry of 0x3A8190). */
extern "C" void hdfury_framemap_rcs_begin(ppu_context* ctx)
{
    if (!hdfury_framemap_on()) return;
    const uint32_t sp = (uint32_t)ctx->gpr[1];
    const uint32_t f1 = rd64lo(sp), f2 = rd64lo(f1);
    t_site = { (uint32_t)ctx->lr, rd64lo(f1 + 16), rd64lo(f2 + 16) };
    t_in_rcs = true;
    std::lock_guard<std::mutex> l(g_mu);
    g_sites[t_site].streams++;
}

/* live_rcs.cpp: op 30 draws Edge segment x with the copy of R at Rc. */
extern "C" void hdfury_framemap_rcs_draw(uint32_t Rc, uint32_t x)
{
    if (!hdfury_framemap_on()) return;
    const std::pair<uint32_t, uint32_t> mat{ rd32(Rc + 0xC4), rd32(Rc + 0xCC) };
    std::lock_guard<std::mutex> l(g_mu);
    g_sites[t_site].draws++;
    g_materials[mat]++;
    g_site_materials[std::get<0>(t_site)].insert(mat);
    g_segments.insert(x & ~0xFu);
}

extern "C" void hdfury_framemap_rcs_end(unsigned ops)
{
    if (!hdfury_framemap_on()) return;
    t_in_rcs = false;
    std::lock_guard<std::mutex> l(g_mu);
    g_sites[t_site].ops += ops;
    report_locked();
}

/* edge_submit.cpp: the Edge builder was called. */
uint32_t gcm_cur(uint32_t c);
namespace { thread_local uint32_t t_edge_before, t_edge_lr, t_edge_R; }
/* edge_submit.cpp: the Edge builder (R in r3) begins (done 0) or returns
 * (done 1). Called from the PPU, not an RCS stream, its commands go to R's
 * gcm context (R+0x154): registered as its caller's, like the draw writers. */
extern "C" void hdfury_framemap_edge_call(ppu_context* ctx, int done)
{
    if (!hdfury_framemap_on() || t_in_rcs) return;
    const uint32_t R = done ? t_edge_R : (uint32_t)ctx->gpr[3];
    if (!done) {
        t_edge_R = R;
        t_edge_lr = (uint32_t)ctx->lr;
        t_edge_before = R && R < 0xF0000000u ? gcm_cur(rd32(R + 0x154)) : 0;
        std::lock_guard<std::mutex> l(g_mu);
        g_edge_outside++;
        return;
    }
    const uint32_t after = t_edge_before ? gcm_cur(rd32(R + 0x154)) : 0;
    if (after > t_edge_before) hdfury_framemap_rcs_range(t_edge_before, after, t_edge_lr);
}

/* The game's own draw writers, owned here only to count them by caller
 * (with the set-fragment-program call, 0x460D38, for the material binds):
 *   0x461124, 0x46119C  BEGIN_END only (immediate-mode / inline-data draws)
 *   0x461238            DRAW_INDEX_ARRAY
 *   0x4613D0            DRAW_ARRAYS
 * The native Edge builder writes its own draws (counted as builder calls). */
namespace {
void count_call(uint32_t fn, ppu_context* ctx)
{
    if (!hdfury_framemap_on()) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_direct[fn << 0]++;
    g_direct_by[{ fn, (uint32_t)ctx->lr }]++;
}
}  // namespace
/* r3 is the gcm context (begin, end, current at +8): the commands the call
 * wrote are [current before, current after), registered as the caller's. */
uint32_t gcm_cur(uint32_t c)
{
    if (!c || c >= 0xF0000000u) return 0;
    const uint32_t b = rd32(c), e = rd32(c + 4), cur = rd32(c + 8);
    return b <= cur && cur <= e && e - b < (64u << 20) ? cur : 0;
}
#define FM_COUNT(ADDR)                                                           \
    void func_##ADDR##_lifted(ppu_context* ctx);                                 \
    void (func_##ADDR)(ppu_context* ctx)                                         \
    {                                                                            \
        if (!hdfury_framemap_on()) { func_##ADDR##_lifted(ctx); return; }        \
        count_call(0x##ADDR##u, ctx);                                            \
        const uint32_t c = (uint32_t)ctx->gpr[3], lr = (uint32_t)ctx->lr;        \
        const uint32_t before = gcm_cur(c);                                      \
        func_##ADDR##_lifted(ctx);                                               \
        const uint32_t after = gcm_cur(c);                                       \
        if (before && after > before && 0x##ADDR##u != 0x460D38u)                \
            hdfury_framemap_rcs_range(before, after, lr);   /* draws only */      \
    }
/* ---- shaders: how many distinct programs the game binds ------------------
 * 0x45ED7C loads a vertex program (r4 load slot, r5 instruction count,
 * r6 the microcode's address); 0x460D38 sets a fragment program (r4 its
 * offset | location + 1). The game copies fragment programs into a ring with
 * their constants patched in, so they are told apart by structure
 * (rsx_fp_structure_key: instructions, not inline constants). A pair is a
 * fragment program with the last vertex program loaded on that thread. */
extern "C" uint32_t cellGcmResolveLocated(int is_local, uint32_t offset);
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);
namespace {
thread_local uint64_t t_vp;
}  // namespace
void func_0045ED7C_lifted(ppu_context* ctx);
void (func_0045ED7C)(ppu_context* ctx)
{
    if (hdfury_framemap_on()) {
        const uint32_t n = (uint32_t)ctx->gpr[5], ea = (uint32_t)ctx->gpr[6];
        if (n && n <= 512 && ea && ea < 0xF0000000u) {
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0; i < n * 16; i += 4) h = (h ^ rd32(ea + i)) * 1099511628211ull;
            t_vp = h;
            std::lock_guard<std::mutex> l(g_mu);
            g_vps.insert(h);
        }
    }
    func_0045ED7C_lifted(ctx);
}
void func_00460D38_lifted(ppu_context* ctx);
void (func_00460D38)(ppu_context* ctx)
{
    if (hdfury_framemap_on()) {
        count_call(0x460D38u, ctx);
        const uint32_t v = (uint32_t)ctx->gpr[4];
        const uint32_t ea = cellGcmResolveLocated((v & 3) == 1, v & ~3u);
        if (ea && ea < 0xF0000000u) {
            const uint8_t* p = vm_base + ea;
            const uint32_t size = rsx_fp_program_size(p, 0x8000);
            const uint64_t k = size ? rsx_fp_structure_key(p, size, 0) : 0;
            if (k) {
                std::lock_guard<std::mutex> l(g_mu);
                g_fps.insert(k);
                g_pairs.insert({ t_vp, k });
            }
        }
    }
    func_00460D38_lifted(ctx);
}
FM_COUNT(00461124)
FM_COUNT(0046119C)
FM_COUNT(00461238)
FM_COUNT(004613D0)
