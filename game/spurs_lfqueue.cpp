/*
 * SPURS lock-free queue (CellSpursLFQueue), owned end to end by the port.
 *
 * WipEout HD's FIOS file layer feeds an SPU task through a CellSpursLFQueue
 * (any-to-any, 32-byte entries, depth 12): a FIOS media thread pushes with
 * _cellSpursLFQueuePushBody, the SPU task pops, and the thread then waits on an
 * event flag the task sets when the request is done. ps3recomp implements only
 * the queue's initializer, so the push was faked as success, the task slept in
 * WAIT_SIGNAL forever, and FIOS deadlocked.
 *
 * The real protocol is a lock-free state machine on the queue's 128-byte cache
 * line, shared between PPU code and the SPU's own (lifted) libspurs. Rather
 * than re-derive it, this file implements BOTH ends:
 *
 *   PPU  _cellSpursLFQueuePushBody  (NID 0x8A85674D), registered as an HLE
 *   SPU  hdfury_spu_lfq_pop_begin / _end
 *                                   hooks at the top of the task's two lifted
 *                                   pop routines (inserted at configure time;
 *                                   see game/CMakeLists.txt, HDFURY_SPU_HOOKS)
 *
 * Both meet in a host-side ring buffer keyed by the queue's guest address, so
 * they cannot disagree about the format. The queue line in guest memory is
 * left as _cellSpursLFQueueInitialize wrote it; only size (+0x10) and depth
 * (+0x14) are read from it. Each SPU task runs on its own host thread, so a
 * blocking pop is a plain condition-variable wait.
 *
 * Written for this port from observed behaviour (FIOS's call pattern and the
 * task's pop call site); no code is taken from other emulators.
 */
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "spu_context.h"   /* C++-aware itself: not inside extern "C" */

extern "C" {
extern uint8_t* vm_base;
void ps3_hle_register(uint32_t nid, const char* name, void* handler);
}

namespace {

uint32_t be32(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

constexpr uint64_t kErrNull = 0x80410911u;   /* CELL_SPURS_TASK_ERROR_NULL_POINTER */
constexpr uint64_t kErrAlign = 0x80410910u;  /* CELL_SPURS_TASK_ERROR_ALIGN */
constexpr uint64_t kErrBusy = 0x8041010Au;   /* CELL_SYNC_ERROR_BUSY */

struct Queue {
    uint32_t size = 0, depth = 0;
    std::deque<std::vector<uint8_t>> items;
    std::deque<std::chrono::steady_clock::time_point> stamps;   /* push time per item */
    std::condition_variable not_empty, not_full;
};

std::mutex g_mu;
std::unordered_map<uint32_t, Queue> g_queues;

/* HDFURY_LFQ_STATS=<s>: per-interval push/pop counts and latencies. */
std::atomic<uint64_t> st_push, st_pop, st_wait_us, st_wait_max_us, st_full, st_empty_waits, st_task_us, st_task_max_us;
_Thread_local std::chrono::steady_clock::time_point t_last_pop_done;
void st_max(std::atomic<uint64_t>& m, uint64_t v) { uint64_t o = m; while (v > o && !m.compare_exchange_weak(o, v)) {} }

/* The queue for a guest address, created on first use from the line that
 * _cellSpursLFQueueInitialize wrote. Caller holds g_mu. */
Queue& queue_for(uint32_t ea)
{
    auto it = g_queues.find(ea);
    if (it != g_queues.end()) return it->second;
    Queue& q = g_queues[ea];
    q.size = be32(ea + 0x10);
    q.depth = be32(ea + 0x14);
    if (!q.depth) q.depth = 1;
    fprintf(stderr, "[lfqueue] q=0x%08X size=%u depth=%u (host ring)\n", ea, q.size, q.depth);
    return q;
}

/* _cellSpursLFQueuePushBody(CellSpursLFQueue* queue, const void* buffer, bool isBlocking) */
uint64_t lfqueue_push_body(uint64_t queue_ea, uint64_t data_ea, uint64_t is_blocking,
                           uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)
{
    const uint32_t ea = (uint32_t)queue_ea, src = (uint32_t)data_ea;
    if (!ea || !src) return kErrNull;
    if (ea & 127u) return kErrAlign;

    std::unique_lock<std::mutex> lock(g_mu);
    Queue& q = queue_for(ea);
    if (q.items.size() >= q.depth) {
        st_full++;
        if (!(is_blocking & 1)) return kErrBusy;
        q.not_full.wait(lock, [&] { return q.items.size() < q.depth; });
    }
    q.items.emplace_back(vm_base + src, vm_base + src + q.size);
    q.stamps.push_back(std::chrono::steady_clock::now());
    st_push++;
    static int logged;
    if (logged < 8) {
        logged++;
        fprintf(stderr, "[lfqueue] push q=0x%08X (%zu queued)\n", ea, q.items.size());
    }
    q.not_empty.notify_one();
    return 0;
}

}  // namespace

/* The SPU task pops in two calls (its libspurs, lifted):
 *
 *   begin(queue, req, isBlocking)   LS 0x94B0 in the FIOS task
 *   end(queue, req)                 LS 0x9398
 *
 * r3 = queue EA (low word of the preferred doubleword); r4 = LS address of a
 * request block of three big-endian words: +0 LS destination (16-aligned),
 * +4 slot index (written by begin), +8 DMA tag (<= 31). The lifted begin
 * claims a slot and starts an asynchronous DMA of the entry into +0 under
 * +8's tag; end waits for that tag and releases the slot. The entry is then
 * read from the destination. Here begin copies the entry straight into local
 * store, so end has nothing left to do.
 *
 * Each hook returns nonzero when it handled the call: r3 holds the result and
 * the lifted function returns through the link register. Anything that is not
 * a well-formed request on a queue we own falls through to the lifted code. */

namespace {

uint32_t ls_be32(const spu_context* ctx, uint32_t lsa)
{
    const uint8_t* p = ctx->ls + (lsa & SPU_LS_MASK);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

void ls_put_be32(spu_context* ctx, uint32_t lsa, uint32_t v)
{
    uint8_t* p = ctx->ls + (lsa & SPU_LS_MASK);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

void set_r3(spu_context* ctx, uint32_t v)
{
    memset(&ctx->gpr[3], 0, sizeof ctx->gpr[3]);
    ctx->gpr[3]._u32[0] = v;
}

/* The request block and queue address, or false if this is not a call the
 * hooks should take over (the lifted code then validates and reports). */
bool decode(const spu_context* ctx, uint32_t* ea, uint32_t* req, uint32_t* dst)
{
    *ea = ctx->gpr[3]._u32[1];
    *req = ctx->gpr[4]._u32[0] & SPU_LS_MASK;
    if (!*ea || (*ea & 127u) || !*req || *req + 12 > SPU_LS_SIZE) return false;
    *dst = ls_be32(ctx, *req) & SPU_LS_MASK;
    return *dst && !(*dst & 15u) && ls_be32(ctx, *req + 8) <= 31;
}

}  // namespace

extern "C" int hdfury_spu_lfq_pop_begin(spu_context* ctx)
{
    uint32_t ea, req, dst;
    if (!decode(ctx, &ea, &req, &dst)) return 0;
    const bool blocking = ctx->gpr[5]._u32[0] != 0;

    /* Time the task spent serving the previous request: from its last pop to
     * this call. */
    const auto entered = std::chrono::steady_clock::now();
    if (t_last_pop_done.time_since_epoch().count()) {
        uint64_t t = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(entered - t_last_pop_done).count();
        st_task_us += t; st_max(st_task_max_us, t);
    }

    std::unique_lock<std::mutex> lock(g_mu);
    Queue& q = queue_for(ea);
    if (q.items.empty()) {
        if (!blocking) { set_r3(ctx, 0x80410901u); return 1; }   /* CELL_SPURS_TASK_ERROR_AGAIN */
        st_empty_waits++;
        q.not_empty.wait(lock, [&] { return !q.items.empty(); });
    }
    std::vector<uint8_t> item = std::move(q.items.front());
    {
        auto now = std::chrono::steady_clock::now();
        uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(now - q.stamps.front()).count();
        q.stamps.pop_front();
        st_pop++; st_wait_us += us; st_max(st_wait_max_us, us);
        t_last_pop_done = now;
    }
    q.items.pop_front();
    q.not_full.notify_one();
    lock.unlock();

    if (dst + item.size() <= SPU_LS_SIZE) memcpy(ctx->ls + dst, item.data(), item.size());
    ls_put_be32(ctx, req + 4, 0);   /* slot index: unused by our end() */
    set_r3(ctx, 0);
    static int logged;
    if (logged < 8) {
        logged++;
        fprintf(stderr, "[lfqueue] pop  q=0x%08X -> LS 0x%05X (%zu bytes)\n", ea, dst, item.size());
    }
    return 1;
}

extern "C" int hdfury_spu_lfq_pop_end(spu_context* ctx)
{
    uint32_t ea, req, dst;
    if (!decode(ctx, &ea, &req, &dst)) return 0;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        if (!g_queues.count(ea)) return 0;   /* not a queue our begin() served */
    }
    set_r3(ctx, 0);
    return 1;
}

/* Called from stubs.cpp's ps3_load_prx_modules, before the game runs. */
extern "C" void hdfury_register_lfqueue(void)
{
    ps3_hle_register(0x8A85674Du, "_cellSpursLFQueuePushBody", (void*)lfqueue_push_body);
    const char* e = getenv("HDFURY_LFQ_STATS");
    const int secs = e ? atoi(e) : 0;
    if (secs > 0)
        std::thread([secs] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(secs));
                uint64_t push = st_push.exchange(0), pop = st_pop.exchange(0);
                uint64_t wait = st_wait_us.exchange(0), wmax = st_wait_max_us.exchange(0);
                uint64_t task = st_task_us.exchange(0), tmax = st_task_max_us.exchange(0);
                uint64_t full = st_full.exchange(0), idle = st_empty_waits.exchange(0);
                fprintf(stderr,
                        "[lfq] %llu push %llu pop | queued->popped avg %llu us max %llu | "
                        "task per request avg %llu us max %llu | full %llu, task idle-waits %llu\n",
                        (unsigned long long)push, (unsigned long long)pop,
                        (unsigned long long)(pop ? wait / pop : 0), (unsigned long long)wmax,
                        (unsigned long long)(pop ? task / pop : 0), (unsigned long long)tmax,
                        (unsigned long long)full, (unsigned long long)idle);
                fflush(stderr);
            }
        }).detach();
}
