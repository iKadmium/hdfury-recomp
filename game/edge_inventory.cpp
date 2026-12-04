/*
 * Edge geometry job inventory (reverse-engineering aid; port-owned).
 *
 * The Edge job module (jobmod_f976d268e0cf) enters at LS 0x4030, which loads
 * eight words from the job's parameter block (*(arg + 0x20)) into r3..r10 and
 * calls the job's main function at LS 0x6500. A hook there (game/CMakeLists.txt,
 * HDFURY_JOBMOD_HOOKS) records those eight parameters and, for each one that
 * looks like a local-store address, the 64 bytes it points at. The hook never
 * handles the call: the lifted job runs exactly as before.
 *
 *   HDFURY_EDGE_INVENTORY=<file>[,<delay s>[,<max jobs>]]
 *
 * The delay counts from the first Edge job (the intro flyover has some), not
 * from process start; in the race-driving script ~50 s lands in the race.
 *
 * Binary records, one per job: u32 magic 'EDGJ', u32 sequence, u64 microseconds
 * since the first record, u32 r3..r10 (host order), then 8 x 64 bytes of local
 * store (zeros where a parameter isn't a plausible LS address). Off when unset:
 * one flag test per job.
 *
 * Written for this port from the module's own code; no Edge source is used.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "spu_context.h"

namespace {
std::mutex g_mu;
FILE* g_f;
int g_state = -1;            // -1 unread, 0 off, 1 waiting, 2 recording, 3 done
std::chrono::steady_clock::time_point g_start, g_t0;
uint32_t g_max, g_n, g_cn;
FILE* g_cf;                  // <file>.ctx: Edge's context at the culling call

void init()
{
    const char* e = getenv("HDFURY_EDGE_INVENTORY");
    if (!e || !*e) { g_state = 0; return; }
    char path[512] = "";
    double delay = 0;
    unsigned max = 30000;
    const char* c1 = strchr(e, ',');
    size_t n = c1 ? (size_t)(c1 - e) : strlen(e);
    if (n >= sizeof path) n = sizeof path - 1;
    memcpy(path, e, n);
    if (c1) {
        delay = atof(c1 + 1);
        const char* c2 = strchr(c1 + 1, ',');
        if (c2) max = (unsigned)atoi(c2 + 1);
    }
    g_f = fopen(path, "wb");
    if (!g_f) { g_state = 0; return; }
    char cpath[520];
    snprintf(cpath, sizeof cpath, "%s.ctx", path);
    g_cf = fopen(cpath, "wb");
    g_max = max;
    g_start = std::chrono::steady_clock::now() +
              std::chrono::microseconds((long long)(delay * 1e6));
    g_state = 1;
    fprintf(stderr, "[edge-inv] recording up to %u jobs to %s after %.0f s\n", max, path, delay);
}
}  // namespace

extern "C" int hdfury_edge_job_observe(spu_context* ctx)
{
    if (g_state == 0 || g_state == 3) return 0;
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state < 0) init();
    if (g_state == 0 || g_state == 3) return 0;
    const auto now = std::chrono::steady_clock::now();
    if (now < g_start) return 0;
    if (g_state == 1) { g_state = 2; g_t0 = now; }

    struct {
        uint32_t magic, seq;
        uint64_t us;
        uint32_t r[8];
    } h;
    h.magic = 0x4A474445u;   // 'EDGJ'
    h.seq = g_n;
    h.us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(now - g_t0).count();
    for (int i = 0; i < 8; i++) h.r[i] = ctx->gpr[3 + i]._u32[0];
    fwrite(&h, sizeof h, 1, g_f);
    for (int i = 0; i < 8; i++) {
        uint8_t buf[64] = {0};
        const uint32_t a = h.r[i];
        if (a && a < SPU_LS_SIZE - 64 && (a & 3u) == 0) memcpy(buf, ctx->ls + a, 64);
        fwrite(buf, 64, 1, g_f);
    }
    if ((g_n + 1) % 1000u == 0) { fflush(g_f); if (g_cf) fflush(g_cf); }   // runs end by being killed
    if (++g_n >= g_max) {
        fclose(g_f);
        g_f = nullptr;
        if (g_cf) { fclose(g_cf); g_cf = nullptr; }
        g_state = 3;
        fprintf(stderr, "[edge-inv] %u jobs recorded (%u culling contexts)\n", g_n, g_cn);
    }
    return 0;
}

/* At the job's call to Edge's culling function (LS 0x6830; r88 is Edge's
 * context, r97 the culling flavor the game chose): 1 KB of the context, then
 * 64 bytes at each of its first 64 words that looks like an LS pointer (zeros
 * otherwise), into <file>.ctx. Record: u32 'EDGC', u32 job sequence, u32 r88,
 * u32 r97, 1024 bytes, 64 x 64 bytes. */
extern "C" int hdfury_edge_cull_observe(spu_context* ctx)
{
    if (g_state != 2 || !g_cf) return 0;
    std::lock_guard<std::mutex> lock(g_mu);
    if (g_state != 2 || !g_cf) return 0;
    const uint32_t base = ctx->gpr[88]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t h[4] = { 0x43474445u, g_n, base, ctx->gpr[97]._u32[0] };
    fwrite(h, sizeof h, 1, g_cf);
    uint8_t blk[1024] = {0};
    if (base + 1024 <= SPU_LS_SIZE) memcpy(blk, ctx->ls + base, 1024);
    fwrite(blk, 1024, 1, g_cf);
    for (int i = 0; i < 64; i++) {
        const uint32_t w = ((uint32_t)blk[4 * i] << 24) | ((uint32_t)blk[4 * i + 1] << 16) |
                           ((uint32_t)blk[4 * i + 2] << 8) | blk[4 * i + 3];
        uint8_t d[64] = {0};
        if (w >= 0x100 && w < SPU_LS_SIZE - 64 && (w & 15u) == 0) memcpy(d, ctx->ls + w, 64);
        fwrite(d, 64, 1, g_cf);
    }
    g_cn++;
    return 0;
}
