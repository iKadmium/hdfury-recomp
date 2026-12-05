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
unsigned g_ls_left, g_ls_big, g_ls_done, g_ls_every = 1, g_ls_seen;
thread_local int t_ls_pick = -1;   // this thread's current job's snapshot number
/* The last GETs this thread made (the job manager fetches a job's buffers
 * before the job starts): ea, size, lsa. */
thread_local uint32_t t_get_ring[64][3];
thread_local unsigned t_get_n;

void ls_write(const spu_context* ctx, int n, const char* sfx)
{
    char path[520];
    snprintf(path, sizeof path, "%s_%03d%s", g_ls_prefix, n, sfx);
    if (FILE* f = fopen(path, "wb")) { fwrite(ctx->ls, 1, SPU_LS_SIZE, f); fclose(f); }
}
}  // namespace


/* HDFURY_EDGE_REPEAT=<delay s>,<seconds>: how often Edge repeats itself.
 * Every job gets an input key at 0x67E8 (its configuration, its parameter
 * block's scale/offset/count/stride, and its vertex records); the PUT
 * observer hashes the index list it writes and notes whether its per-vertex
 * term is all ffffff00; the hole's PUT ends the job. Every 5 s: jobs, distinct
 * keys, repeats, keys whose index list differed (the key would be unsafe),
 * and jobs whose per-vertex term varied. */
#include <unordered_map>
#include <vector>
namespace {
int g_rep_state = -1;                 // -1 unread, 0 off, 1 on, 2 done
std::chrono::steady_clock::time_point g_rep_start, g_rep_end, g_rep_last;
std::mutex g_rep_mu;
std::unordered_map<uint64_t, uint64_t> g_rep_map;
unsigned long long g_rep_jobs, g_rep_new, g_rep_conflict, g_rep_term_var, g_rep_term_none, g_rep_term_const;
unsigned long long g_rep_cls[4][2][4];
/* Same configuration and parameters, different vertex bytes: where they differ. */
std::unordered_map<uint64_t, std::vector<uint8_t>> g_rep_first;
unsigned long long g_rep_vdiff, g_rep_vsame, g_rep_offhist[64], g_rep_diffbytes, g_rep_diffrecs, g_rep_recs;
thread_local int t_rep_cls_s, t_rep_cls_m;
thread_local int t_rep_on;
thread_local uint64_t t_rep_key, t_rep_idx;
thread_local uint32_t t_rep_hole, t_rep_nv, t_rep_ni;
thread_local int t_rep_term;          // -1 none seen, 0 constant, 1 varies

uint64_t fnv(uint64_t h, const uint8_t* p, size_t n)
{
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
}  // namespace

static void edge_put_observe(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);

static void edge_repeat_begin(spu_context* ctx)
{
    t_rep_on = 0;
    if (g_rep_state == 0 || g_rep_state == 2) return;
    if (g_rep_state < 0) {
        std::lock_guard<std::mutex> lock(g_rep_mu);
        if (g_rep_state < 0) {
            const char* e = getenv("HDFURY_EDGE_REPEAT");
            g_rep_state = 0;
            if (!e || !*e) return;
            double delay = atof(e), secs = 10;
            if (const char* c = strchr(e, ',')) secs = atof(c + 1);
            const auto now = std::chrono::steady_clock::now();
            g_rep_start = now + std::chrono::microseconds((long long)(delay * 1e6));
            g_rep_end = g_rep_start + std::chrono::microseconds((long long)(secs * 1e6));
            g_rep_last = g_rep_start;
            g_spu_put_observer = edge_put_observe;
            g_rep_state = 1;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < g_rep_start) return;
    if (now >= g_rep_end) {
        std::lock_guard<std::mutex> lock(g_rep_mu);
        if (g_rep_state == 1) {
            g_rep_state = 2;
            fprintf(stderr, "[edge-repeat] done: %llu jobs, %zu distinct inputs\n", g_rep_jobs, g_rep_map.size());
        }
        return;
    }
    const uint32_t ctxa = ctx->gpr[88]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t src = ctx->gpr[82]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t blk = ctx->gpr[84]._u32[0] & (SPU_LS_SIZE - 1);
    if (ctxa + 16 > SPU_LS_SIZE || blk + 0x38 > SPU_LS_SIZE) return;
    auto be32 = [&](uint32_t a) { const uint8_t* q = ctx->ls + a; return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
    t_rep_nv = ((uint32_t)ctx->ls[ctxa + 8] << 8) | ctx->ls[ctxa + 9];
    t_rep_ni = ((uint32_t)ctx->ls[ctxa + 10] << 8) | ctx->ls[ctxa + 11];
    const uint32_t stride = be32(blk + 0x34);
    if (stride == 0 || stride > 64 || src + t_rep_nv * stride > SPU_LS_SIZE) return;
    uint64_t h = 0xCBF29CE484222325ull;
    h = fnv(h, ctx->ls + ctxa, 16);
    h = fnv(h, ctx->ls + blk + 0x10, 0x28);
    h = fnv(h, ctx->ls + src, (size_t)t_rep_nv * stride);
    t_rep_key = h;
    {   /* the configuration-and-parameters key, and the byte-level comparison */
        uint64_t k2 = fnv(0xCBF29CE484222325ull, ctx->ls + ctxa, 16);
        k2 = fnv(k2, ctx->ls + blk + 0x10, 0x28);
        const size_t n = (size_t)t_rep_nv * stride;
        std::lock_guard<std::mutex> lock(g_rep_mu);
        auto it = g_rep_first.find(k2);
        if (it == g_rep_first.end()) {
            if (g_rep_first.size() < 20000) g_rep_first.emplace(k2, std::vector<uint8_t>(ctx->ls + src, ctx->ls + src + n));
        } else if (it->second.size() == n) {
            const uint8_t* a = it->second.data(); const uint8_t* b = ctx->ls + src;
            if (memcmp(a, b, n) == 0) g_rep_vsame++;
            else {
                g_rep_vdiff++;
                for (size_t r = 0; r < t_rep_nv; r++) {
                    int d = 0;
                    for (uint32_t o = 0; o < stride; o++)
                        if (a[r * stride + o] != b[r * stride + o]) { g_rep_offhist[o]++; g_rep_diffbytes++; d = 1; }
                    g_rep_diffrecs += d;
                }
                g_rep_recs += t_rep_nv;
            }
        }
    }
    t_rep_cls_s = stride == 14 ? 0 : stride == 18 ? 1 : stride == 22 ? 2 : 3;
    /* identity 3x4 at context +0xA0 = static geometry */
    t_rep_cls_m = !(be32(ctxa + 0xA0) == 0x3F800000u && be32(ctxa + 0xA4) == 0 &&
                    be32(ctxa + 0xB4) == 0x3F800000u && be32(ctxa + 0xC8) == 0x3F800000u);
    t_rep_hole = be32(blk + 4);
    t_rep_idx = 0;
    t_rep_term = -1;
    t_rep_on = 1;
}

static void edge_repeat_put(uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (!t_rep_on) return;
    if (ea == t_rep_hole) {
        t_rep_on = 0;
        std::lock_guard<std::mutex> lock(g_rep_mu);
        g_rep_jobs++;
        auto it = g_rep_map.find(t_rep_key);
        unsigned long long* c = g_rep_cls[t_rep_cls_s][t_rep_cls_m];
        c[0]++; c[2] += t_rep_nv;
        if (it == g_rep_map.end()) { g_rep_map.emplace(t_rep_key, t_rep_idx); g_rep_new++; c[1]++; c[3] += t_rep_nv; }
        else if (it->second != t_rep_idx) g_rep_conflict++;
        if (t_rep_term < 0) g_rep_term_none++; else if (t_rep_term) g_rep_term_var++; else g_rep_term_const++;
        const auto now = std::chrono::steady_clock::now();
        if (now - g_rep_last >= std::chrono::seconds(5)) {
            g_rep_last = now;
            fprintf(stderr, "[edge-repeat] %llu jobs: %llu distinct inputs (%.1f%% repeats), %llu index conflicts; "
                            "per-vertex term: %llu constant, %llu varying, %llu none\n",
                    g_rep_jobs, g_rep_new, 100.0 * (double)(g_rep_jobs - g_rep_new) / (double)g_rep_jobs,
                    g_rep_conflict, g_rep_term_const, g_rep_term_var, g_rep_term_none);
            fprintf(stderr, "[edge-repeat]   same config+params: %llu identical vertex data, %llu different "
                            "(%.1f%% of their records differ); differing bytes by record offset:",
                    g_rep_vsame, g_rep_vdiff, g_rep_recs ? 100.0 * (double)g_rep_diffrecs / (double)g_rep_recs : 0.0);
            for (int o = 0; o < 24; o++) fprintf(stderr, " %d:%llu", o, g_rep_offhist[o]);
            fprintf(stderr, "\n");
            static const char* sn[4] = { "14", "18", "22", "??" };
            for (int a = 0; a < 4; a++)
                for (int b = 0; b < 2; b++) {
                    const unsigned long long* c = g_rep_cls[a][b];
                    if (!c[0]) continue;
                    fprintf(stderr, "[edge-repeat]   stride %s %-6s: %8llu jobs, %5.1f%% new; %10llu vertices, %5.1f%% in new jobs\n",
                            sn[a], b ? "moving" : "static", c[0], 100.0 * (double)c[1] / (double)c[0],
                            c[2], 100.0 * (double)c[3] / (double)c[2]);
                }
        }
        return;
    }
    const uint32_t isz = (t_rep_ni * 2 + 15) & ~15u;
    if (!t_rep_idx && size == isz) { t_rep_idx = fnv(0xCBF29CE484222325ull, ls, size); return; }
    if (t_rep_term < 0 && size == t_rep_nv * 4) {
        int var = 0;
        for (uint32_t i = 0; i < size; i += 4)
            if (ls[i] != 0xFF || ls[i + 1] != 0xFF || ls[i + 2] != 0xFF || ls[i + 3] != 0) { var = 1; break; }
        t_rep_term = var;
    }
}

/* The job is picked at its main function (LS 0x6500), then snapshotted at
 * each phase: <prefix>_<n>.a.ls at 0x6500, .b.ls after the job manager has
 * handed it its buffers (0x6650), .pre.ls just before the calls that
 * transform the vertices (0x67E8), and .ls at the culling call (0x6830). */
static void edge_put_observe(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_get_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
static void edge_get_observe(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t* r = t_get_ring[t_get_n++ & 63];
    r[0] = ea; r[1] = size; r[2] = (uint32_t)(ls - ctx->ls);
}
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
        /* ,<every>: take every <every>-th job (spread over time; 80
         * consecutive jobs are a few milliseconds of one frame) */
        const char* c3 = c2 ? strchr(c2 + 1, ',') : nullptr;
        if (c3 && atoi(c3 + 1) > 0) g_ls_every = (unsigned)atoi(c3 + 1);
        g_ls_start = std::chrono::steady_clock::now() + std::chrono::microseconds((long long)(delay * 1e6));
        g_ls_state = 1;
        g_spu_put_observer = edge_put_observe;
        g_spu_get_observer = edge_get_observe;
    }
    if (!g_ls_left || std::chrono::steady_clock::now() < g_ls_start) return 0;
    if (g_ls_seen++ % g_ls_every) return 0;
    t_ls_pick = (int)g_ls_done;
    ls_write(ctx, t_ls_pick, ".a.ls");
    {   /* the GETs that brought this job in, oldest first: u32 ea, size, lsa */
        char path[520];
        snprintf(path, sizeof path, "%s_%03d.gets", g_ls_prefix, t_ls_pick);
        if (FILE* f = fopen(path, "wb")) {
            const unsigned n = t_get_n < 64 ? t_get_n : 64;
            for (unsigned i = 0; i < n; i++) fwrite(t_get_ring[(t_get_n - n + i) & 63], 12, 1, f);
            fclose(f);
        }
    }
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


/* ---- HDFURY_EDGE_NATIVE=1: skip the Edge job (experiment) ----------------
 * With culling off, an Edge job copies an index list the RSX could read where
 * it is, computes a per-vertex term, and writes a few commands into its
 * command-buffer hole. Here, at the point Edge has built its context (0x67E8),
 * the port writes the hole itself and the job ends:
 *   - the index array points at the game's own index list (the GET that
 *     filled LS 0x14800), drawn as triangles in chunks of 256 as Edge does;
 *   - the per-vertex term, when the job has one (parameter block +0x38), is
 *     the constant "unlit" ff ff ff 00: the attribute's array is disabled and
 *     its constant value set (1, 1, 1, 0). Dynamic vertex light is missing.
 *     Its slot follows the record stride (14 -> 3, 18 -> 4, 22 -> 5).
 * Then the main function's epilogue (0x68E0) is done here: the saved link
 * register, the 1,200-byte frame, r80-r97 and r126; the hook returns 1 and
 * the inserted SPU_RET returns to the job manager. Anything unexpected runs
 * the lifted job as before. Counts every 5 s. */
extern "C" void gcm_note_spu_put(uint32_t ea, uint32_t size);
extern "C" uint8_t* vm_base;
namespace {
int g_nat = -1;
std::atomic<unsigned long long> g_nat_done, g_nat_fall[6];
std::chrono::steady_clock::time_point g_nat_last;
std::mutex g_nat_mu;

inline void be_put(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
inline uint32_t ls_be(const spu_context* c, uint32_t a) { const uint8_t* q = c->ls + (a & (SPU_LS_SIZE - 1)); return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; }

int nat_fall(int why) { g_nat_fall[why]++; return 0; }
}  // namespace

static int edge_native(spu_context* ctx)
{
    if (g_nat == 0) return 0;
    if (g_nat < 0) {
        const char* e = getenv("HDFURY_EDGE_NATIVE");
        g_nat = e && *e == '1';
        if (!g_nat) return 0;
        g_spu_get_observer = edge_get_observe;
        g_nat_last = std::chrono::steady_clock::now();
        fprintf(stderr, "[edge-native] on: Edge jobs write their holes natively (constant vertex term)\n");
    }
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - g_nat_last >= std::chrono::seconds(5)) {
            std::lock_guard<std::mutex> lock(g_nat_mu);
            if (now - g_nat_last >= std::chrono::seconds(5)) {
                g_nat_last = now;
                fprintf(stderr, "[edge-native] %llu jobs native; lifted: %llu no index GET, %llu address, %llu hole too small, %llu stride, %llu other\n",
                        g_nat_done.load(), g_nat_fall[0].load(), g_nat_fall[1].load(), g_nat_fall[2].load(),
                        g_nat_fall[3].load(), g_nat_fall[4].load());
            }
        }
    }
    const uint32_t cx = ctx->gpr[88]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t blk = ctx->gpr[84]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t ni = ((uint32_t)ctx->ls[cx + 10] << 8) | ctx->ls[cx + 11];
    const uint32_t hole_bytes = (uint32_t)ctx->ls[cx + 1] * 16u;
    const uint32_t hole = ls_be(ctx, blk + 4);
    const uint32_t stride = ls_be(ctx, blk + 0x34);
    const int term = ls_be(ctx, blk + 0x38) != 0;
    if (!ni || ni % 3) return nat_fall(4);
    const int slot = stride == 14 ? 3 : stride == 18 ? 4 : stride == 22 ? 5 : -1;
    if (term && slot < 0) return nat_fall(3);
    /* the index list: the latest GET into LS 0x14800 of the right size */
    uint32_t iea = 0;
    for (unsigned k = 0; k < 64 && k < t_get_n; k++) {
        const uint32_t* r = t_get_ring[(t_get_n - 1 - k) & 63];
        if (r[2] == 0x14800 && r[1] >= ni * 2 && r[1] < ni * 2 + 32) { iea = r[0]; break; }
    }
    if (!iea) return nat_fall(0);
    if (iea < 0x40000000u || iea >= 0x50000000u || hole < 0x40000000u || hole >= 0x50000000u) return nat_fall(1);
    /* the commands */
    uint32_t w[80]; unsigned n = 0;
    if (term) {
        w[n++] = (1u << 18) | (0x1740u + 4u * (uint32_t)slot); w[n++] = 0;          /* array off */
        w[n++] = (4u << 18) | (0x1C00u + 16u * (uint32_t)slot);                     /* constant  */
        w[n++] = 0x3F800000u; w[n++] = 0x3F800000u; w[n++] = 0x3F800000u; w[n++] = 0;
    }
    w[n++] = (1u << 18) | 0x1714u; w[n++] = 0;
    w[n++] = (2u << 18) | 0x181Cu; w[n++] = iea - 0x40000000u; w[n++] = 0x11;        /* main, u16 */
    w[n++] = (1u << 18) | 0x1808u; w[n++] = 5;                                      /* triangles */
    const uint32_t nargs = (ni + 255) / 256;
    if (n + 1 + nargs + 2 > hole_bytes / 4 || n + 1 + nargs + 2 > 80) return nat_fall(2);
    w[n++] = 0x40000000u | (nargs << 18) | 0x1824u;
    for (uint32_t a = 0; a < nargs; a++) {
        const uint32_t first = a * 256, cnt = ni - first < 256 ? ni - first : 256;
        w[n++] = ((cnt - 1) << 24) | first;
    }
    w[n++] = (1u << 18) | 0x1808u; w[n++] = 0;
    /* into the hole, its first word (the self-jump the walker parks on) last */
    uint8_t* dst = vm_base + hole;
    for (unsigned i = n; i < hole_bytes / 4; i++) be_put(dst + 4 * i, 0);
    for (unsigned i = 1; i < n; i++) be_put(dst + 4 * i, w[i]);
    std::atomic_thread_fence(std::memory_order_release);
    be_put(dst, w[0]);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    gcm_note_spu_put(hole, hole_bytes);
    /* the main function's epilogue (0x68E0) */
    const uint32_t sp = ctx->gpr[1]._u32[0] & (SPU_LS_SIZE - 1);
    ctx->gpr[0] = spu_ls_read128(ctx, sp + 0x4C0);
    for (int k = 0; k < 4; k++) ctx->gpr[1]._u32[k] += 1200u;
    const uint32_t nsp = ctx->gpr[1]._u32[0] & (SPU_LS_SIZE - 1);
    for (int r = 80; r <= 97; r++) ctx->gpr[r] = spu_ls_read128(ctx, nsp - 0x10u * (uint32_t)(r - 79));
    ctx->gpr[126] = spu_ls_read128(ctx, nsp - 0x130u);
    g_nat_done++;
    return 1;
}

extern "C" int hdfury_edge_predecode_observe(spu_context* ctx)
{
    if (edge_native(ctx)) return 1;
    edge_repeat_begin(ctx);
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
    {   /* and the GET ring again: what arrived since the job started */
        char path[520];
        snprintf(path, sizeof path, "%s_%03d.gets2", g_ls_prefix, t_ls_pick);
        if (FILE* f = fopen(path, "wb")) {
            const unsigned n = t_get_n < 64 ? t_get_n : 64;
            for (unsigned i = 0; i < n; i++) fwrite(t_get_ring[(t_get_n - n + i) & 63], 12, 1, f);
            fclose(f);
        }
    }
    /* t_ls_pick stays set: the job's output PUTs come after this point. The
     * next job's start (phase a) clears it. */
}

/* Every PUT a picked job makes, appended to <prefix>_<n>.puts: u32 ea, u32
 * size, u32 lsa, u32 0 (host order), then the bytes. Set as the runtime's PUT
 * observer while HDFURY_EDGE_LSDUMP is armed. */
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
static void edge_put_observe(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    edge_repeat_put(ea, ls, size);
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
