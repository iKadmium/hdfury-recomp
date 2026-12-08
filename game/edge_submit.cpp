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
 * The goal is to do Edge's work here, natively, with no job, queue or SPU.
 * For now this wraps the lifted builder (func_003A6880_lifted) and records
 * what it is given and what it produces, to learn its data from real calls:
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
#include <vector>

#include "ppu_recomp.h"   /* ppu_context, vm_base, func_003A6880 */

void func_003A6880_lifted(ppu_context* ctx);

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
}  // namespace

void (func_003A6880)(ppu_context* ctx)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    if (g_state == 0 || g_state == 3) { func_003A6880_lifted(ctx); return; }
    std::unique_lock<std::mutex> lock(g_mu);
    if (g_state < 0) init();
    if (g_state == 1 && std::chrono::steady_clock::now() >= g_start) {
        g_state = 2;
        fprintf(stderr, "[edge-submit] %llu builder calls so far; recording\n", g_calls.load());
    }
    if (g_state != 2) { lock.unlock(); func_003A6880_lifted(ctx); return; }
    capture(ctx);
    if (--g_left == 0) {
        g_state = 3;
        fclose(g_f);
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
        fprintf(stderr, "[edge-submit] capture done: %u calls; %llu builder calls in %.1f s\n", g_seq, g_calls.load(), s);
    }
}
