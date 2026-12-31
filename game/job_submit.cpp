// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * job_submit.cpp -- the Wws job queue's submit (guest 0x0047A1A4), owned to
 * see who submits what: the start of doing a queue's jobs natively
 * (docs/SPU_JOBS.md). RayMesh jobs are done natively instead
 * (raymesh.cpp); everything else is the game's own submit.
 *
 * HDFURY_SUBMIT_STATS=<s> (diagnostics): every <s> seconds, submits per
 * second by the queue's workload id (+8 of the queue object, as the barrier
 * reads it) and by the game's call site. The submit's arguments: r3 a handle
 * it fills in (the queue position at +0, the queue at +4), r4 the queue
 * object, r5 the job's descriptor, r6 the worker count for the wake-up
 * (0x004794C0). The submit is reached through a
 * library wrapper, so the site is taken two frames up the guest stack (the
 * back chain at 0(r1), each frame's saved LR at +16), as well as the direct
 * return address.
 *
 * HDFURY_SUBMIT_DUMP=<wid> (diagnostics): the first 12 descriptors submitted
 * to that workload, 224 bytes each (they are that far apart), with their call
 * site, and the 112 bytes at the address in its second entry (RayMesh: the
 * query).
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>
#include <cstring>

#include "ppu_recomp.h"

extern uint8_t* vm_base;
void func_0047A1A4_lifted(ppu_context* ctx);
bool hdfury_raymesh_submit(uint32_t queue, uint32_t desc);   /* raymesh.cpp */

namespace {
uint32_t be32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
bool plausible(uint32_t ea) { return ea >= 0x10000u && ea < 0x40000000u; }

/* The saved LR of the frame whose stack pointer is sp (64-bit slot at +16; the guest's addresses fit the low word). */
uint32_t saved_lr(uint32_t sp) { return plausible(sp) ? be32(sp + 16 + 4) : 0; }
uint32_t back_chain(uint32_t sp) { return plausible(sp) ? be32(sp + 4) : 0; }

std::mutex g_mu;
std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, unsigned> g_sites;   /* wid, lr, up1, up2 -> calls */
std::chrono::steady_clock::time_point g_next;

struct Pair { uint32_t in, out, site; };
std::vector<Pair> g_pairs;    /* HDFURY_SUBMIT_DUMP: queries and their result slots, one batch */
uint32_t g_pair_queue;
bool g_pairs_done;

void report_locked(int secs)
{
    const auto now = std::chrono::steady_clock::now();
    if (now < g_next) return;
    g_next = now + std::chrono::seconds(secs);
    std::multimap<unsigned, std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, std::greater<unsigned>> by;
    for (auto& [k, n] : g_sites) by.emplace(n, k);
    fprintf(stderr, "[submit] job submits by workload and call site, last %d s:\n", secs);
    int rows = 0;
    for (auto& [n, k] : by) {
        if (rows++ >= 24) break;
        fprintf(stderr, "[submit]   wid %2u  %8.1f/s  lr 0x%08X  up 0x%08X  0x%08X\n", std::get<0>(k), n / (double)secs,
                std::get<1>(k), std::get<2>(k), std::get<3>(k));
    }
    g_sites.clear();
}
}  // namespace

void (func_0047A1A4)(ppu_context* ctx)
{
    static const int secs = [] { const char* e = getenv("HDFURY_SUBMIT_STATS"); return e ? atoi(e) : 0; }();
    if (secs > 0) {
        const uint32_t q = (uint32_t)ctx->gpr[4];
        const uint32_t wid = plausible(q) ? be32(q + 8) : 0xFFu;
        const uint32_t sp0 = (uint32_t)ctx->gpr[1];                  /* the caller's frame */
        const uint32_t sp1 = back_chain(sp0), sp2 = back_chain(sp1);
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_next.time_since_epoch().count() == 0) g_next = std::chrono::steady_clock::now() + std::chrono::seconds(secs);
        g_sites[{ wid < 64 ? wid : 0xFFu, (uint32_t)ctx->lr, saved_lr(sp1), saved_lr(sp2) }]++;
        report_locked(secs);
    }
    static const int dump_wid = [] { const char* e = getenv("HDFURY_SUBMIT_DUMP"); return e && *e ? atoi(e) : -1; }();
    if (dump_wid >= 0) {
        const uint32_t q = (uint32_t)ctx->gpr[4], d = (uint32_t)ctx->gpr[5];
        static std::atomic<int> dumped{0};
        if (plausible(q) && (int)be32(q + 8) == dump_wid && plausible(d) && dumped.fetch_add(1) < 12) {
            const uint32_t sp1 = back_chain((uint32_t)ctx->gpr[1]);
            std::string hex;
            for (uint32_t o = 0; o < 224; o += 4) {
                char b[40]; snprintf(b, sizeof b, "%s%08X", o % 32 ? " " : "\n[submit-dump]   ", be32(d + o));
                hex += b;
            }
            const uint32_t in = be32(d + 0x1C);   /* the second entry's address */
            if (plausible(in))
                for (uint32_t o = 0; o < 112; o += 4) {
                    char b[40]; snprintf(b, sizeof b, "%s%08X", o % 32 ? " " : "\n[submit-dump]   in ", be32(in + o));
                    hex += b;
                }
            fprintf(stderr, "[submit-dump] wid %d descriptor 0x%08X site 0x%08X workers %u:%s\n", dump_wid, d,
                    saved_lr(sp1), (unsigned)ctx->gpr[6], hex.c_str());
        }
    }
    /* A query and its result, together: noted here (after ~30 s of submits),
     * printed by the barrier once the queue's jobs are done (hdfury_job_barrier_passed). */
    if (dump_wid >= 0) {
        const uint32_t q = (uint32_t)ctx->gpr[4], d = (uint32_t)ctx->gpr[5];
        static std::atomic<int> seen{0};
        if (plausible(q) && (int)be32(q + 8) == dump_wid && plausible(d) && seen.fetch_add(1) >= 30 * 3000) {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_pairs.size() < 14 && !g_pairs_done) {
                g_pair_queue = q;
                g_pairs.push_back({ be32(d + 0x1C), be32(d + 0x4C), saved_lr(back_chain((uint32_t)ctx->gpr[1])) });
            }
        }
    }
    /* Jobs the port does itself (raymesh.cpp): done here, never submitted.
     * The builder does not use the handle the submit fills in (r3); the
     * submit returns it, so r3 is left as it came. */
    if (hdfury_raymesh_submit((uint32_t)ctx->gpr[4], (uint32_t)ctx->gpr[5])) return;
    /* SweepVolume (5) and MaintParticles (7): the game asks for one worker, and
     * its main thread waits while that one does the batch in a row -- a job a
     * craft, up to 30 of particles. The jobs of a batch share nothing they
     * write, and both queues may have six workers: ask for more
     * (docs/SPU_JOBS.md). HDFURY_JOB_WORKERS=1: as the game has it. */
    static const unsigned workers = [] {
        const char* e = getenv("HDFURY_JOB_WORKERS");
        const int n = e && *e ? atoi(e) : 4;
        return (unsigned)(n < 1 ? 1 : n > 6 ? 6 : n);
    }();
    if (const uint32_t q = (uint32_t)ctx->gpr[4]; plausible(q)) {
        const uint32_t wid = be32(q + 8);
        if ((wid == 5 || wid == 7) && (uint32_t)ctx->gpr[6] < workers) ctx->gpr[6] = workers;
    }
    func_0047A1A4_lifted(ctx);
}

/* light_probes.cpp's barrier, after the game's: the queue's jobs up to its sync are done. */
void hdfury_job_barrier_passed(uint32_t queue)
{
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_pairs.empty() || g_pairs_done || queue != g_pair_queue) return;
    g_pairs_done = true;
    auto words = [](const char* tag, uint32_t ea, uint32_t bytes) {
        std::string s;
        for (uint32_t o = 0; o < bytes; o += 4) {
            const uint32_t w = be32(ea + o);
            float f; memcpy(&f, &w, 4);
            char b[64]; snprintf(b, sizeof b, "%s%08X(%g)", o % 16 ? " " : (std::string("\n[submit-pair]   ") + tag + " +" + std::to_string(o) + ": ").c_str(), w, (double)f);
            s += b;
        }
        return s;
    };
    /* HDFURY_SUBMIT_MEMDUMP=<dir>,<ea>:<bytes>[,...] (diagnostics): those guest
     * bytes, as they are now, into <dir>/<ea>.bin -- for working out formats
     * offline. Game data: keep it out of the repo. */
    if (const char* e = getenv("HDFURY_SUBMIT_MEMDUMP"); e && *e) {
        std::string all(e);
        const size_t c = all.find(',');
        const std::string dir = all.substr(0, c);
        for (size_t at = c; at != std::string::npos && at + 1 < all.size();) {
            const size_t next = all.find(',', at + 1);
            const std::string item = all.substr(at + 1, next == std::string::npos ? std::string::npos : next - at - 1);
            at = next;
            unsigned ea = 0, n = 0;
            if (sscanf(item.c_str(), "%x:%u", &ea, &n) != 2 || !plausible(ea) || !n || n > (1u << 20)) continue;
            char path[1024];
            snprintf(path, sizeof path, "%s/%08X.bin", dir.c_str(), ea);
            if (FILE* f = fopen(path, "wb")) { fwrite(vm_base + ea, 1, n, f); fclose(f); }
        }
        fprintf(stderr, "[submit-pair] memory dumped to %s\n", dir.c_str());
    }
    for (const Pair& p : g_pairs) {
        if (!plausible(p.in) || !plausible(p.out)) continue;
        fprintf(stderr, "[submit-pair] site 0x%08X query 0x%08X result 0x%08X:%s%s\n", p.site, p.in, p.out,
                words("q", p.in, 112).c_str(), words("r", p.out, 176).c_str());
    }
}
