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

extern "C" int hdfury_edge_phase_a(spu_context* ctx);
extern "C" int hdfury_edge_job_observe(spu_context* ctx)
{
    hdfury_edge_phase_a(ctx);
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
/* HDFURY_EDGE_LSDUMP=<prefix>,<delay s>,<count>: for <count> jobs, write the
 * whole local store twice: <prefix>_<n>.pre.ls just before Edge decodes the
 * job's vertex streams (LS 0x67E8, after the inputs have arrived) and
 * <prefix>_<n>.ls at its call to culling (0x6830), when the decoded attribute
 * tables have replaced the inputs. 256 KB each, for working out Edge's stream
 * formats offline. At most a quarter are jobs of over 256 vertices, so small
 * ones (easy to read) dominate. Delay as above. */
namespace {
std::mutex g_ls_mu;
int g_ls_state = -1;
char g_ls_prefix[480];
std::chrono::steady_clock::time_point g_ls_start;
unsigned g_ls_left, g_ls_big, g_ls_done;
thread_local int t_ls_pick = -1;   // this thread's current job's snapshot number

void ls_write(const spu_context* ctx, int n, const char* sfx)
{
    char path[520];
    snprintf(path, sizeof path, "%s_%03d%s", g_ls_prefix, n, sfx);
    if (FILE* f = fopen(path, "wb")) { fwrite(ctx->ls, 1, SPU_LS_SIZE, f); fclose(f); }
}
}  // namespace

/* The job is picked at its main function (LS 0x6500), then snapshotted at
 * each phase: <prefix>_<n>.a.ls at 0x6500, .b.ls after the job manager has
 * handed it its buffers (0x6650), .pre.ls just before the calls that
 * transform the vertices (0x67E8), and .ls at the culling call (0x6830). */
static void edge_put_observe(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" int hdfury_edge_phase_a(spu_context* ctx)
{
    std::lock_guard<std::mutex> lock(g_ls_mu);
    t_ls_pick = -1;
    if (g_ls_state == 0) return 0;
    if (g_ls_state < 0) {
        const char* e = getenv("HDFURY_EDGE_LSDUMP");
        g_ls_state = 0;
        if (!e || !*e) return 0;
        const char* c1 = strchr(e, ',');
        size_t n = c1 ? (size_t)(c1 - e) : strlen(e);
        if (n >= sizeof g_ls_prefix) n = sizeof g_ls_prefix - 1;
        memcpy(g_ls_prefix, e, n); g_ls_prefix[n] = 0;
        double delay = c1 ? atof(c1 + 1) : 0;
        const char* c2 = c1 ? strchr(c1 + 1, ',') : nullptr;
        g_ls_left = c2 ? (unsigned)atoi(c2 + 1) : 32;
        g_ls_start = std::chrono::steady_clock::now() + std::chrono::microseconds((long long)(delay * 1e6));
        g_ls_state = 1;
        g_spu_put_observer = edge_put_observe;
    }
    if (!g_ls_left || std::chrono::steady_clock::now() < g_ls_start) return 0;
    t_ls_pick = (int)g_ls_done;
    ls_write(ctx, t_ls_pick, ".a.ls");
    g_ls_done++; g_ls_left--;
    return 0;
}

extern "C" int hdfury_edge_phase_b(spu_context* ctx)
{
    if (t_ls_pick < 0) return 0;
    std::lock_guard<std::mutex> lock(g_ls_mu);
    ls_write(ctx, t_ls_pick, ".b.ls");
    return 0;
}

extern "C" int hdfury_edge_predecode_observe(spu_context* ctx)
{
    if (t_ls_pick < 0) return 0;
    std::lock_guard<std::mutex> lock(g_ls_mu);
    ls_write(ctx, t_ls_pick, ".pre.ls");
    char path[520];   /* and the 128 registers, as the SPU holds them (u32 x 4, host order) */
    snprintf(path, sizeof path, "%s_%03d.pre.regs", g_ls_prefix, t_ls_pick);
    if (FILE* f = fopen(path, "wb")) { fwrite(ctx->gpr, 16, 128, f); fclose(f); }
    return 0;
}

static void edge_lsdump(spu_context* ctx)
{
    if (t_ls_pick < 0) return;
    std::lock_guard<std::mutex> lock(g_ls_mu);
    ls_write(ctx, t_ls_pick, ".ls");
    /* t_ls_pick stays set: the job's output PUTs come after this point. The
     * next job's start (phase a) clears it. */
}

/* Every PUT a picked job makes, appended to <prefix>_<n>.puts: u32 ea, u32
 * size, u32 lsa, u32 0 (host order), then the bytes. Set as the runtime's PUT
 * observer while HDFURY_EDGE_LSDUMP is armed. */
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
static void edge_put_observe(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (t_ls_pick < 0 || size > 0x40000u) return;
    char path[520];
    snprintf(path, sizeof path, "%s_%03d.puts", g_ls_prefix, t_ls_pick);
    if (FILE* f = fopen(path, "ab")) {
        const uint32_t h[4] = { ea, size, (uint32_t)(ls - ctx->ls), 0 };
        fwrite(h, sizeof h, 1, f);
        fwrite(ls, 1, size, f);
        fclose(f);
    }
}

extern "C" int hdfury_edge_cull_observe(spu_context* ctx)
{
    edge_lsdump(ctx);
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
