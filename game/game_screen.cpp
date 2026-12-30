// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * game_screen.cpp -- which of the game's screens is up (game_screen.h).
 *
 * The game switches screens through one function (boot_skip.cpp wraps it),
 * with the screen's name. Some names are layers of their own ("Top",
 * "Blank", the race's "HUD") and say nothing about where the player is.
 */
#include "game_screen.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "rsx_vk_pipeline_list.h"

extern "C" unsigned cellPad_presses(void);   /* patch 0084 */

namespace {
std::mutex g_mu;
std::string g_screen;
std::atomic<bool> g_racing{false}, g_demo{false};
std::atomic<unsigned> g_demo_presses{0};   /* as the demo began */

bool is_race(const std::string& s)
{
    /* The title's demos are races too ("Demo Launch", "Demo Launch Real",
     * "Demo InGame"); "Reset Demo...", between two of them, is not. */
    return s == "Launch Game" || s == "InGame" || s.compare(0, 11, "Demo Launch") == 0 || s == "Demo InGame" ||
           s.find("Pause") != std::string::npos;
}
}  // namespace

void hdfury_screen_switch(const char* name)
{
    std::string to;
    for (int i = 0; i < 64 && name[i] >= 0x20 && name[i] < 0x7F; i++) to += name[i];
    if (to.empty() || to == "HUD" || to == "Top" || to == "Blank" || to == "NULL") return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (to == g_screen) return;
    g_screen = to;
    g_racing = is_race(to);
    const bool demo = to.compare(0, 5, "Demo ") == 0;
    if (demo && !g_demo) g_demo_presses = cellPad_presses();
    g_demo = demo;
    static const bool log = [] { const char* e = std::getenv("HDFURY_SCREENS"); return e && *e == '1'; }();
    if (log) std::fprintf(stderr, "[screen] %s%s\n", to.c_str(), g_racing ? " (racing)" : "");
    rsx_vkpl_trace_mark(("screen " + to + (g_racing ? " (racing)" : "")).c_str());   /* PS3RECOMP_PIPELINE_TRACE */
}

std::string hdfury_screen()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_screen;
}

bool hdfury_racing() { return g_racing.load(); }
bool hdfury_demo_leaving() { return g_demo.load() && cellPad_presses() != g_demo_presses.load(); }
