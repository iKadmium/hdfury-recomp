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
#include <cstring>
#include <iterator>
#include <map>
#include <unordered_map>
#include <string>
#include <algorithm>
#include <mutex>
#include <set>
#include <tuple>
#include <vector>

#include "rsx_dispatch.h"
#include "ppu_recomp.h"

extern uint8_t* vm_base;
extern "C" unsigned rsx_draw_engine_guest_draws(void);
extern "C" void (*volatile g_rsx_draw_observer)(const void* sf);   /* patch 0039 */
extern "C" void (*volatile g_gcm_method_observer)(uint32_t ea, uint32_t m, uint32_t v);   /* patch 0039 */
extern "C" const uint8_t* volatile g_gcm_method_bits;   /* patch 0043 */

extern "C" const rsx_dispatch* rsx_draw_engine_state(void);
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
void on_method(uint32_t ea, uint32_t m, uint32_t v);
void mc_method(uint32_t ea, uint32_t m, uint32_t v);
extern void (*g_mc_prev)(uint32_t, uint32_t, uint32_t);
void trace_draw(uint32_t color, uint32_t zeta);
extern uint32_t g_tr_target;
extern int g_tr_state;
extern std::chrono::steady_clock::time_point g_tr_at;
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
                f == 0x4613D0u ? "draw arrays" : f == 0x461124u || f == 0x46119Cu ? "begin/end draw" :
                "vertex constants", n / secs);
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
        if (getenv("HDFURY_MCOUNT")) { g_mc_prev = g_gcm_method_observer; g_gcm_method_bits = nullptr; g_gcm_method_observer = mc_method; }
        if (g_on) { g_t0 = std::chrono::steady_clock::now(); g_rsx_draw_observer = on_draw; fprintf(stderr, "[framemap] on\n"); }
        if (const char* t = getenv("HDFURY_PASSTRACE")) {
            g_tr_target = (uint32_t)strtoul(t, nullptr, 16) & 0x7FFFFFFFu;
            const char* c = strchr(t, ',');
            g_tr_at = std::chrono::steady_clock::now() + std::chrono::seconds(c ? atoi(c + 1) : 30);
            g_tr_state = 1;
            g_gcm_method_bits = nullptr;   /* every method */
            g_gcm_method_observer = on_method;
            fprintf(stderr, "[passtrace] armed for target %08X\n", g_tr_target);
        }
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

/* HDFURY_MCOUNT=1: the walker's 3D methods per frame, by kind and by the
 * source that wrote them (site_of), and how many rewrite the value already
 * there, every 10 s (docs/RENDERER.md, "The command stream"). */
void (*g_mc_prev)(uint32_t, uint32_t, uint32_t);
const char* mc_kind(uint32_t m)
{
    if (m >= 0x1EFC && m < 0x2000) return "vertex constants";
    if (m >= 0x0B80 && m < 0x0C00 || m == 0x1E9C || m == 0x1EA0) return "vertex program";
    if (m == 0x1808 || m == 0x1814 || m == 0x1824 || m == 0x1818 || m == 0x1800) return "draw";
    if (m >= 0x1A00 && m < 0x1C00 || m >= 0x1840 && m < 0x1880 || m >= 0x0900 && m < 0x0A00) return "texture";
    if (m >= 0x1680 && m < 0x1800 || m >= 0x1C00 && m < 0x1E00 || m == 0x1738 || m == 0x173C || m == 0x181C) return "vertex arrays";
    if (m == 0x08E4 || m >= 0x1D60 && m < 0x1D70) return "fragment program";
    if (m >= 0x0180 && m < 0x0300) return "surface";
    if (m == 0x0100) return "nop/marker";
    return "render state";
}
void mc_method(uint32_t ea, uint32_t m, uint32_t v)
{
    if (g_mc_prev) g_mc_prev(ea, m, v);
    if (m >> 13) return;   /* subchannel 0 */
    static std::map<std::string, unsigned long long> kinds;
    static std::map<uint32_t, unsigned long long> sites;
    static std::map<std::pair<uint32_t, std::string>, unsigned long long> both;
    static unsigned f0; static auto t0 = std::chrono::steady_clock::now(); static unsigned long long total;
    const char* k = mc_kind(m & 0x1FFC);
    {   /* rewrites of what the same unbroken run of commands already wrote: the
         * redundancy a producer could skip, since it wrote them in that order */
        static std::unordered_map<uint32_t, uint32_t> run;
        static uint32_t last_ea;
        struct K { unsigned long long all = 0, run = 0; };
        static std::map<std::string, K> by_kind;
        static std::map<uint32_t, K> by_site;
        static unsigned long long runs;
        const rsx_dispatch* w = rsx_draw_engine_state();
        if (ea - last_ea > 512u) { run.clear(); runs++; }   /* backwards, or a jump: another run */
        last_ea = ea;
        const uint32_t mm = m & 0x1FFC;
        uint32_t key = 0;
        if (mm >= 0x1F00 && mm < 0x1F80) {
            const uint32_t word = (mm - 0x1F00) >> 2;
            key = 0x100000u + (w->regs[0x1EFC >> 2] + (word >> 2)) * 4 + (word & 3);
        } else if (mm >= 0x0B80 && mm < 0x0C00) {
            key = 0x200000u + w->regs[0x1E9C >> 2] * 4 + (((mm - 0x0B80) >> 2) & 3);
        } else if (mm != 0x1808 && mm != 0x1824 && mm != 0x1814 && mm != 0x0100 && mm != 0x1800 && mm != 0x17C8) {
            key = mm >> 2;
        }
        K& kk = by_kind[k];
        K& ks = by_site[site_of(ea)];
        kk.all++; ks.all++;
        if (key) {
            auto it = run.find(key);
            if (it != run.end() && it->second == v) { kk.run++; ks.run++; }
            run[key] = v;
        }
        static auto rt = std::chrono::steady_clock::now();
        static unsigned rf0;
        if (std::chrono::steady_clock::now() - rt > std::chrono::seconds(10)) {
            rt = std::chrono::steady_clock::now();
            const unsigned f = cellGcm_flip_request_count();
            const double fr = rf0 ? std::max(1u, f - rf0) : 600.0;
            rf0 = f;
            fprintf(stderr, "[mcount] runs of unbroken commands: %.0f a frame; words its own run already wrote, per frame:\n", runs / fr);
            for (auto& [n, c] : by_kind)
                fprintf(stderr, "[mcount]   %-18s %8.0f of %8.0f (%.0f%%)\n", n.c_str(), c.run / fr, c.all / fr, 100.0 * c.run / std::max(1ull, c.all));
            std::vector<std::pair<unsigned long long, uint32_t>> v2;
            for (auto& [a2, c] : by_site) v2.push_back({ c.all, a2 });
            std::sort(v2.rbegin(), v2.rend());
            for (size_t i = 0; i < v2.size() && i < 10; i++) {
                const K& c = by_site[v2[i].second];
                fprintf(stderr, "[mcount]   source %08X %8.0f of %8.0f (%.0f%%)\n", v2[i].second, c.run / fr, c.all / fr,
                        100.0 * c.run / std::max(1ull, c.all));
            }
            by_kind.clear(); by_site.clear(); runs = 0;
        }
    }
    {   /* rewrites of what the register file already holds (before this write lands) */
        static unsigned long long same_c, all_c, same_v, all_v, same_r, all_r;
        const rsx_dispatch* w = rsx_draw_engine_state();
        const uint32_t mm = m & 0x1FFC;
        if (mm >= 0x1F00 && mm < 0x1F80) {
            const uint32_t word = (mm - 0x1F00) >> 2, slot = w->regs[0x1EFC >> 2] + (word >> 2);
            all_c++; if (slot < RSX_DSP_NUM_CONSTANTS && w->constants[slot][word & 3] == v) same_c++;
        } else if (mm >= 0x0B80 && mm < 0x0C00) {
            const uint32_t at = w->regs[0x1E9C >> 2] * 4 + (((mm - 0x0B80) >> 2) & 3);
            all_v++; if (at < RSX_DSP_VP_WORDS && w->vp[at] == v) same_v++;
        } else if (mm != 0x1EFC && mm != 0x1E9C && mm != 0x1808 && mm != 0x1824 && mm != 0x1814 && mm != 0x0100 && mm != 0x1800) {
            all_r++; if (w->regs[mm >> 2] == v) same_r++;
        }
        static auto rt = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - rt > std::chrono::seconds(10)) {
            rt = std::chrono::steady_clock::now();
            fprintf(stderr, "[mcount] unchanged: constants %.0f%% of %llu, program words %.0f%% of %llu, other registers %.0f%% of %llu\n",
                    100.0 * same_c / std::max(1ull, all_c), all_c, 100.0 * same_v / std::max(1ull, all_v), all_v,
                    100.0 * same_r / std::max(1ull, all_r), all_r);
            same_c = all_c = same_v = all_v = same_r = all_r = 0;
        }
    }
    const uint32_t st = site_of(ea);
    kinds[k]++; sites[st]++; both[{ st, k }]++; total++;
    const auto now = std::chrono::steady_clock::now();
    if (now - t0 < std::chrono::seconds(10)) return;
    const unsigned f = cellGcm_flip_request_count();
    const double fr = f0 ? std::max(1u, f - f0) : 600.0;
    fprintf(stderr, "[mcount] %.0f method words a frame\n", total / fr);
    for (auto& [n, c] : kinds) fprintf(stderr, "[mcount]   %-18s %8.0f\n", n.c_str(), c / fr);
    std::vector<std::pair<unsigned long long, uint32_t>> v2;
    for (auto& [a, c] : sites) v2.push_back({ c, a });
    std::sort(v2.rbegin(), v2.rend());
    for (size_t i = 0; i < v2.size() && i < 12; i++) {
        std::string ks;
        for (auto& [bk, c] : both) if (bk.first == v2[i].second && c / fr >= 20) ks += " " + bk.second + ":" + std::to_string((unsigned long long)(c / fr));
        fprintf(stderr, "[mcount]   source %08X %8.0f |%s\n", v2[i].second, v2[i].first / fr, ks.c_str());
    }
    kinds.clear(); sites.clear(); both.clear(); total = 0; t0 = now; f0 = f;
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
    trace_draw(color, zeta);
}

/* ---- HDFURY_PASSTRACE=<surface offset hex>[,<delay s>] ---------------------
 * Once, after <delay> s (default 30), one frame's 3D methods around the
 * draws into that target (colour or depth offset as the pass list prints
 * it, without the location bit): from 150 methods before its first draw to
 * its last, each with the caller of the game function that wrote it (0: a
 * write the frame map does not attribute). Through the walker's method
 * observer (patch 0039). */
struct Meth { uint32_t ea, m, v; };
std::vector<Meth> g_tr;              /* this frame's methods */
size_t g_tr_first = SIZE_MAX, g_tr_last = 0;
unsigned g_tr_flip = ~0u;
uint32_t g_tr_target;
int g_tr_state = -1;                 /* -1 unread, 0 off/done, 1 armed */
std::chrono::steady_clock::time_point g_tr_at;

void trace_frame_end()
{
    if (g_tr_first != SIZE_MAX) {
        const size_t a = g_tr_first > 150 ? g_tr_first - 150 : 0;
        fprintf(stderr, "[passtrace] target %08X: methods %zu..%zu of the frame\n", g_tr_target, a, g_tr_last);
        for (size_t i = a; i <= g_tr_last && i < g_tr.size(); i++)
            fprintf(stderr, "[passtrace] %08X  %04X = %08X  by %08X\n", g_tr[i].ea, g_tr[i].m, g_tr[i].v, site_of(g_tr[i].ea));
        g_tr_state = 0;
    }
    g_tr.clear(); g_tr_first = SIZE_MAX; g_tr_last = 0;
}

void on_method(uint32_t ea, uint32_t m, uint32_t v)
{
    if (g_tr_state != 1 || std::chrono::steady_clock::now() < g_tr_at) return;
    const unsigned flip = cellGcm_flip_request_count();
    if (flip != g_tr_flip) { trace_frame_end(); g_tr_flip = flip; if (g_tr_state != 1) return; }
    if (g_tr.size() < 400000) g_tr.push_back({ ea, m, v });
}

void trace_draw(uint32_t color, uint32_t zeta)
{
    if (g_tr_state != 1 || g_tr.empty()) return;
    if ((color & 0x7FFFFFFFu) == g_tr_target || (zeta & 0x7FFFFFFFu) == g_tr_target) {
        if (g_tr_first == SIZE_MAX) g_tr_first = g_tr.size() - 1;
        g_tr_last = g_tr.size() - 1;
    }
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
    /* Older ranges overlapping [lo, hi) keep what lies outside it: a writer
     * called inside an RCS stream splits the stream's range, which stays
     * the stream's around it. */
    auto it = g_ranges.lower_bound(lo);
    if (it != g_ranges.begin()) {
        auto p = std::prev(it);
        if (p->second.first > lo) it = p;
    }
    std::vector<std::pair<uint32_t, std::pair<uint32_t, uint32_t>>> keep;
    while (it != g_ranges.end() && it->first < hi) {
        const uint32_t olo = it->first, ohi = it->second.first, osite = it->second.second;
        if (olo < lo) keep.push_back({ olo, { lo, osite } });
        if (ohi > hi) keep.push_back({ hi, { ohi, osite } });
        it = g_ranges.erase(it);
    }
    for (auto& k : keep) g_ranges[k.first] = k.second;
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
        if (before && after > before && after - before < 0x4000u)                                            \
            hdfury_framemap_rcs_range(before, after, lr);                        \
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
        const uint32_t c = (uint32_t)ctx->gpr[3], lr = (uint32_t)ctx->lr, before = gcm_cur(c);
        func_0045ED7C_lifted(ctx);
        const uint32_t after = gcm_cur(c);
        if (before && after > before && after - before < 0x4000u) hdfury_framemap_rcs_range(before, after, lr);
        return;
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
        const uint32_t c = (uint32_t)ctx->gpr[3], lr = (uint32_t)ctx->lr, before = gcm_cur(c);
        func_00460D38_lifted(ctx);
        const uint32_t after = gcm_cur(c);
        if (before && after > before && after - before < 0x4000u) hdfury_framemap_rcs_range(before, after, lr);
        return;
    }
    func_00460D38_lifted(ctx);
}
/* vertex-program constant writers (method 0x1EFC), counted and attributed */
FM_COUNT(0045E838)
FM_COUNT(0045EBDC)
FM_COUNT(00460E34)
FM_COUNT(00460F88)
FM_COUNT(00461124)
FM_COUNT(0046119C)
FM_COUNT(00461238)
FM_COUNT(004613D0)
