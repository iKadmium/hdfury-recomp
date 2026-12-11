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
#include <map>
#include <mutex>
#include <set>
#include <tuple>

#include "ppu_recomp.h"

extern uint8_t* vm_base;
extern "C" unsigned rsx_draw_engine_guest_draws(void);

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
std::map<uint32_t, std::set<std::pair<uint32_t, uint32_t>>> g_site_materials;   /* call site -> materials */
thread_local bool t_in_rcs = false;
thread_local std::tuple<uint32_t, uint32_t, uint32_t> t_site;
std::chrono::steady_clock::time_point g_t0;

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
    fprintf(stderr, "[framemap] catalogue so far: %zu materials, %zu Edge segments\n", g_materials.size(), g_segments.size());
    g_sites.clear(); g_direct.clear(); g_direct_by.clear(); g_edge_outside = 0;
    g_t0 = now;
}
}  // namespace

extern "C" int hdfury_framemap_on(void)
{
    if (g_on < 0) {
        g_on = getenv("HDFURY_FRAMEMAP") ? 1 : 0;
        if (g_on) { g_t0 = std::chrono::steady_clock::now(); fprintf(stderr, "[framemap] on\n"); }
    }
    return g_on;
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
extern "C" void hdfury_framemap_edge_call(void)
{
    if (!hdfury_framemap_on() || t_in_rcs) return;
    std::lock_guard<std::mutex> l(g_mu);
    g_edge_outside++;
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
#define FM_COUNT(ADDR)                                       \
    void func_##ADDR##_lifted(ppu_context* ctx);             \
    void (func_##ADDR)(ppu_context* ctx)                     \
    {                                                        \
        count_call(0x##ADDR##u, ctx);                        \
        func_##ADDR##_lifted(ctx);                           \
    }
FM_COUNT(00460D38)
FM_COUNT(00461124)
FM_COUNT(0046119C)
FM_COUNT(00461238)
FM_COUNT(004613D0)
