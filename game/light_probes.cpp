/*
 * light_probes.cpp -- each ship's reflection map, natively.
 *
 * Every frame the game gives each ship two environment maps (a 128x64 and a
 * 64x32 A8R8G8B8 image, two sphere-map hemispheres side by side) blended
 * from four of the track's pre-baked light probes, by an SPU job (the
 * LightProbes workload, docs/SPU_JOBS.md). Its PPU side is guest function
 * 0x0004DF2C (owned here, HDFURY_PPU_OWNED), called twice per ship with:
 *   r3: a 16-byte block: u16 width, u16 height, u32 output address, then
 *       four u16 weights (8.8 fixed point: bilinear weights of the ship
 *       between four probes, from its caller);
 *   r4..r7: the four probes' images, the same size as the output.
 * The job: for each pixel, each of R, G, B (bytes 1..3), the weighted sum of
 * the four probes' bytes, >> 8, clamped to 255; alpha (byte 0) set to 255.
 * (Clean-room notes from the lifted job and builder, not a translation.)
 *
 * HDFURY_LIGHT_PROBES: unset, the blend done here (the game still waits for
 * its job, so it gets one of 4 pixels: the job manager's completion is not
 * native yet);
 * "check", the job as before, and its output compared with the blend done
 * here at the ship's next call; "0", the game's job only.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "ppu_recomp.h"

void func_0004DF2C_lifted(ppu_context* ctx);
void func_00479C50_lifted(ppu_context* ctx);
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);
void hdfury_job_barrier_passed(uint32_t queue);   /* job_submit.cpp */
void hdfury_raymesh_barrier(uint32_t queue);      /* raymesh.cpp */
extern "C" void hdfury_tl(char kind, uint32_t a, uint32_t b);   /* frame_timeline.cpp */
void hdfury_raymesh_wait(uint32_t queue);         /* raymesh.cpp */
extern "C" int hdfury_probe_request(uint32_t out, uint32_t w, uint32_t h, const uint32_t* in, const uint16_t* wt);   /* native_render.cpp */

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }

int mode()
{
    static const int m = [] {
        const char* e = getenv("HDFURY_LIGHT_PROBES");
        const int v = !e ? 1 : !strcmp(e, "check") ? 2 : !strcmp(e, "nojob") ? 3 : 0;   /* nojob: diagnostics, no job at all (the game waits) */
        fprintf(stderr, "[probes] %s\n", v == 1 ? "ship reflection maps blended natively" : v == 2 ? "check: the game's job, compared" : "the game's job");
        return v;
    }();
    return m;
}

struct Blend { uint32_t w = 0, h = 0, out = 0, in[4] = {}; uint16_t wt[4] = {}; };

bool read_call(const ppu_context* ctx, Blend& b)
{
    const uint32_t P = (uint32_t)ctx->gpr[3];
    if (P < 0x10000u || P >= 0xF0000000u) return false;
    b.w = rd16(P); b.h = rd16(P + 2); b.out = rd32(P + 4);
    for (int i = 0; i < 4; i++) { b.wt[i] = rd16(P + 8 + 2 * i); b.in[i] = (uint32_t)ctx->gpr[4 + i]; }
    const uint32_t bytes = b.w * b.h * 4;
    if (!b.w || !b.h || bytes > 0x40000u) return false;
    if (b.out < 0x10000u || b.out + bytes > 0xF0000000u) return false;
    for (uint32_t e : b.in) if (e < 0x10000u || e + bytes > 0xF0000000u) return false;
    return true;
}

/* The blend, into dst (w*h*4 bytes, guest layout). */
void blend(const Blend& b, uint8_t* dst)
{
    const uint8_t* s[4];
    for (int i = 0; i < 4; i++) s[i] = vm_base + b.in[i];
    const uint32_t n = b.w * b.h;
    const uint32_t w0 = b.wt[0], w1 = b.wt[1], w2 = b.wt[2], w3 = b.wt[3];
    for (uint32_t p = 0; p < n; p++) {
        const uint32_t o = 4 * p;
        dst[o] = 0xFF;
        for (int c = 1; c < 4; c++) {
            const uint32_t v = (w0 * s[0][o + c] + w1 * s[1][o + c] + w2 * s[2][o + c] + w3 * s[3][o + c]) >> 8;
            dst[o + c] = (uint8_t)(v > 255 ? 255 : v);
        }
    }
}

std::atomic<unsigned long long> g_native{0}, g_gpu{0}, g_declined{0}, g_checked{0}, g_bad{0}, g_ns{0}, g_tokens{0};
/* Since a queue barrier last returned, has a token job gone in? (see below) */
std::atomic<bool> g_need_token{true};
/* Kick mode (default; HDFURY_LIGHT_PROBES_KICK=0: a token job instead): no
 * job at all; the LightProbes queue's workers are woken just before its
 * barrier instead, as a submit would wake them, so they reach the sync. */
std::atomic<uint32_t> g_lp_queue{0};     /* the queue object the builder submits to */
std::atomic<bool> g_lp_pending{false};   /* maps filed since its last barrier */
std::atomic<unsigned long long> g_kicks{0};
bool kick_mode() { static const bool k = !(getenv("HDFURY_LIGHT_PROBES_KICK") && *getenv("HDFURY_LIGHT_PROBES_KICK") == '0'); return k; }
std::mutex g_ck_mu;
struct Two { Blend a, b; int n = 0; };
std::unordered_map<uint32_t, Two> g_last;   /* check: the last two calls per output (the job may not have run the last yet) */
std::atomic<int> g_logs{0};

void report()
{
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    if (std::chrono::steady_clock::now() < next) return;
    next += std::chrono::seconds(10);
    if (mode() == 2)
        fprintf(stderr, "[probes] check: %llu outputs compared, %llu differ\n", g_checked.load(), g_bad.load());
    else
        fprintf(stderr, "[probes] %llu maps blended here, %llu on the GPU (%.1f us a call), %llu left to the job, %llu token jobs, %llu queue wake-ups\n", g_native.load(), g_gpu.load(),
                g_ns.load() / 1000.0 / (double)(g_native.load() + g_gpu.load() ? g_native.load() + g_gpu.load() : 1), g_declined.load(), g_tokens.load(), g_kicks.load());
}
}  // namespace

void (func_0004DF2C)(ppu_context* ctx)
{
    const int m = mode();
    Blend b;
    if (!m || !read_call(ctx, b)) { if (m) g_declined++; func_0004DF2C_lifted(ctx); return; }
    if (m == 3) { blend(b, vm_base + b.out); g_native++; return; }
    if (m == 2) {   /* what the job made of the last call for this output, against the blend */
        Two two;
        {
            std::lock_guard<std::mutex> lk(g_ck_mu);
            Two& t = g_last[b.out];
            two = t;
            t.b = t.a; t.a = b; t.n++;
        }
        const Blend& prev = two.a;
        if (two.n >= 2 && prev.w == b.w && prev.h == b.h && two.b.w == b.w && two.b.h == b.h) {
            static thread_local std::vector<uint8_t> mine, older;
            mine.resize(prev.w * prev.h * 4); older.resize(mine.size());
            blend(prev, mine.data());
            blend(two.b, older.data());
            g_checked++;
            const uint8_t* got = vm_base + prev.out;
            if (memcmp(mine.data(), got, mine.size()) && memcmp(older.data(), got, older.size())) {
                g_bad++;
                if (g_logs++ < 4) {
                    size_t at = 0; while (mine[at] == got[at]) at++;
                    fprintf(stderr, "[probes] check: %ux%u at %08X differs at byte %zu: here %02X, job %02X (weights %u %u %u %u)\n",
                            prev.w, prev.h, prev.out, at, mine[at], got[at], prev.wt[0], prev.wt[1], prev.wt[2], prev.wt[3]);
                }
            }
        }
        func_0004DF2C_lifted(ctx);
        report();
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (hdfury_probe_request(b.out, b.w, b.h, b.in, b.wt)) g_gpu++;   /* blended on the GPU, sampled from there */
    else { blend(b, vm_base + b.out); g_native++; }
    g_ns += (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    /* The game's queue barrier (0x00479C50, below) waits for the job manager's
     * workers to pass the sync command it adds after these jobs, and it is a
     * job going in that wakes them: with none, the barrier never returns. So
     * the first map after a barrier still gets a job, of 4 pixels (the first
     * four, written as the blend here made them); the rest none. */
    if (kick_mode()) {   /* the queue (the builder's: a global's + 0x10), woken at its barrier */
        const uint32_t toc = (uint32_t)ctx->gpr[2];
        g_lp_queue.store(rd32(toc - 0x6CF4) + 0x10);
        g_lp_pending.store(true);
        report();
        return;
    }
    bool expected = true;
    if (!g_need_token.compare_exchange_strong(expected, false)) { report(); return; }
    g_tokens++;
    const uint32_t P = (uint32_t)ctx->gpr[3];
    uint8_t* q = vm_base + P;
    const uint8_t saved[4] = { q[0], q[1], q[2], q[3] };
    q[0] = 0; q[1] = 4; q[2] = 0; q[3] = 1;
    func_0004DF2C_lifted(ctx);
    memcpy(q, saved, 4);
    report();
}

/* The Wws job queue's barrier (guest 0x00479C50, every queue's; r3 the queue
 * object): it waits until the job manager's workers have consumed the queue
 * up to its latest sync command. A submit wakes them (0x004794C0, the game's
 * call of cellSpursReadyCountStore with the queue's SPURS and workload); the
 * sync alone does not. For the LightProbes queue with maps filed and no job,
 * that wake-up is made here first. Token mode: knowing a barrier returned. */
/* HDFURY_BARRIER_STATS (diagnostics): time the game's threads spend in the
 * barrier, by the queue's workload id (+8 of the queue object), every 10 s. */
struct BarrierStat { std::atomic<unsigned long long> ns{0}, n{0}; };
BarrierStat g_bs[32];
void barrier_report()
{
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return;
    next = now + std::chrono::seconds(10);
    std::string line;
    for (int w = 0; w < 32; w++) {
        const unsigned long long n = g_bs[w].n.exchange(0), ns = g_bs[w].ns.exchange(0);
        if (!n) continue;
        char b[96]; snprintf(b, sizeof b, " wid %d: %.1f calls/s, %.1f ms/s;", w, n / 10.0, ns / 1e7);
        line += b;
    }
    fprintf(stderr, "[barrier] time waiting, by workload:%s\n", line.c_str());
}
/* Queues the port did jobs for natively (raymesh.cpp), with no job
 * submitted since their last barrier: the barrier wakes their workers
 * itself, as for LightProbes, or they never reach the queue's sync. */
std::mutex g_nq_mu;
std::vector<uint32_t> g_native_queues;
void hdfury_barrier_native_note(uint32_t queue)
{
    std::lock_guard<std::mutex> lk(g_nq_mu);
    for (uint32_t q : g_native_queues) if (q == queue) return;
    g_native_queues.push_back(queue);
}
bool native_pending(uint32_t queue)
{
    std::lock_guard<std::mutex> lk(g_nq_mu);
    for (size_t i = 0; i < g_native_queues.size(); i++)
        if (g_native_queues[i] == queue) { g_native_queues.erase(g_native_queues.begin() + i); return true; }
    return false;
}

void (func_00479C50)(ppu_context* ctx)
{
    static const bool stats = getenv("HDFURY_BARRIER_STATS") != nullptr;
    const auto bt0 = stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct Done {
        bool on; uint32_t wid; std::chrono::steady_clock::time_point t0;
        ~Done() {
            if (!on) return;
            BarrierStat& b = g_bs[wid & 31];
            b.ns += (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            b.n++;
            barrier_report();
        }
    } done{ stats, stats && ctx->gpr[3] ? rd32((uint32_t)ctx->gpr[3] + 8) : 31u, bt0 };
    const uint32_t q = (uint32_t)ctx->gpr[3];
    const uint32_t wid = q ? rd32(q + 8) : 31u;
    hdfury_tl('B', wid, 0);
    hdfury_raymesh_wait(q);   /* native casts are this queue's jobs: done before its barrier */
    const bool lp = q && q == g_lp_queue.load() && g_lp_pending.exchange(false);
    if (q && (native_pending(q) | lp)) {
        const uint64_t r3 = ctx->gpr[3], r4 = ctx->gpr[4], lr = ctx->lr;
        ctx->gpr[4] = 1;            /* one worker, as the builder's submit asks */
        ctx->lr = 0x00479C50;       /* (a return address inside the library) */
        func_004794C0(ctx);
        while (g_trampoline_fn) { void (*f)(void*) = g_trampoline_fn; g_trampoline_fn = 0; f(ctx); }
        ctx->gpr[3] = r3; ctx->gpr[4] = r4; ctx->lr = lr;
        g_kicks++;
    }
    func_00479C50_lifted(ctx);
    hdfury_tl('b', wid, 0);
    hdfury_job_barrier_passed(q);   /* job_submit.cpp (diagnostics) */
    hdfury_raymesh_barrier(q);      /* raymesh.cpp: check mode */
    g_need_token.store(true);
}
