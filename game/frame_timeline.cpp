// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A frame timeline (HDFURY_TIMELINE=<file>): timestamped events from the
 * threads that make a frame, to see where a frame's time goes between the
 * game thread, the RSX drain and the vblank.
 *
 * Events: "<us> <kind> <tid> <a> <b>" text lines, written by a background
 * thread from a lock-free ring.
 *   G / g   the game's poll-wait loop (func_004521C4) entered / left:
 *           a = the caller, b = what it polls for (at entry) and the polled
 *           value (at exit)
 *   D / d   a drain pass (cellGcm_rsx_process_fifo) begins / ends:
 *           a = flip requests seen so far
 *   P / p   a present begins / ends: a = flip requests seen so far
 *   V       a vblank tick
 *   B / b   a job queue's barrier (light_probes.cpp) entered / left: a = the
 *           queue's workload id
 * tools/timeline.py summarizes a file per frame.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "ppu_recomp.h"

extern uint8_t* vm_base;

namespace {
struct Ev { uint64_t us; uint32_t tid, a, b; char kind; };
constexpr uint32_t kRing = 1u << 18;
Ev g_ev[kRing];
std::atomic<uint32_t> g_head{0}, g_ready[kRing];
FILE* g_out;

uint32_t tid_now()
{
    static thread_local uint32_t id = [] {
        static std::atomic<uint32_t> next{1};
        return next.fetch_add(1);
    }();
    return id;
}

uint64_t now_us()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

void writer()
{
    uint32_t tail = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        while (g_ready[tail & (kRing - 1)].load(std::memory_order_acquire) == tail + 1) {
            const Ev& e = g_ev[tail & (kRing - 1)];
            fprintf(g_out, "%llu %c %u %x %x\n", (unsigned long long)e.us, e.kind, e.tid, e.a, e.b);
            tail++;
        }
        fflush(g_out);
    }
}

/* Started by the first event, not as the program loads: on Android the
 * switches come from env.txt, which main() reads. */
bool timeline_on()
{
    static const bool on = [] {
        const char* f = getenv("HDFURY_TIMELINE");
        if (!f || !*f) return false;
        g_out = fopen(f, "w");
        if (!g_out) { fprintf(stderr, "[timeline] cannot open %s\n", f); return false; }
        std::thread(writer).detach();
        fprintf(stderr, "[timeline] recording to %s\n", f);
        return true;
    }();
    return on;
}

inline uint32_t rd32(uint32_t ea)
{
    if (!ea || ea >= 0xF0000000u) return 0;
    const uint8_t* p = vm_base + ea;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
}  // namespace

extern "C" void hdfury_tl(char kind, uint32_t a, uint32_t b)
{
    if (!timeline_on()) return;
    const uint32_t seq = g_head.fetch_add(1, std::memory_order_relaxed);
    Ev& e = g_ev[seq & (kRing - 1)];
    e.us = now_us(); e.tid = tid_now(); e.a = a; e.b = b; e.kind = kind;
    g_ready[seq & (kRing - 1)].store(seq + 1, std::memory_order_release);
}

/* The game's poll-wait (func_004521C4): it sleeps 30 us at a time
 * (sys_timer_usleep) until *(*(toc+0xE98)) + 8 reaches the value at
 * *(toc+0xE90) + 0x98. Owned only to time it. */
void func_004521C4_lifted(ppu_context* ctx);
void (func_004521C4)(ppu_context* ctx)
{
    if (!timeline_on()) { func_004521C4_lifted(ctx); return; }
    const uint32_t toc = (uint32_t)ctx->gpr[2];
    const uint32_t ctl = rd32(rd32(toc + 0xE98)), want_at = rd32(toc + 0xE90) + 0x98;
    static bool said;
    if (!said) {
        said = true;
        fprintf(stderr, "[timeline] game wait polls 0x%08X (now 0x%X) for the value at 0x%08X (0x%X)\n",
                ctl + 8, rd32(ctl + 8), want_at, rd32(want_at));
    }
    hdfury_tl('G', (uint32_t)ctx->lr, rd32(want_at));
    func_004521C4_lifted(ctx);
    hdfury_tl('g', (uint32_t)ctx->lr, rd32(ctl + 8));
}
