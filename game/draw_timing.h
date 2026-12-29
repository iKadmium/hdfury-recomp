// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * HDFURY_DRAW_TIMING=1 (diagnostic): time every draw's parts, for the
 * "world ms/s", "worst world hook" and per-draw microsecond lines of the
 * 10-second reports. Off by default: with some 10 clock reads a draw, the
 * timing took 7% of the renderer's thread and 5% of the threads that build
 * the draw lists (Snapdragon 8 Gen 3, 2026-12-30).
 */
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdlib>

/* (Read on first use, not at load: Android's env.txt is read in main().) */
inline bool draw_timing()
{
    static const bool on = [] { const char* e = std::getenv("HDFURY_DRAW_TIMING"); return e && *e && *e != '0'; }();
    return on;
}
/* The time in ns, or 0 with the timing off: only for differences that are reported. */
inline uint64_t draw_ns()
{
    if (!draw_timing()) return 0;
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
