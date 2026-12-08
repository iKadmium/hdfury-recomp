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
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "spu_context.h"
#include "edge_light.h"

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
extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t);   /* audio_inventory.cpp */
static void edge_get_observe(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    uint32_t* r = t_get_ring[t_get_n++ & 63];
    r[0] = ea; r[1] = size; r[2] = (uint32_t)(ls - ctx->ls);
    if (auto h = g_audio_get_hook) h(ctx, ea, ls, size);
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
std::atomic<unsigned long long> g_nat_done, g_nat_fall[6], g_nat_kind[128];
std::chrono::steady_clock::time_point g_nat_last;
std::mutex g_nat_mu;

inline void be_put(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
inline uint32_t ls_be(const spu_context* c, uint32_t a) { const uint8_t* q = c->ls + (a & (SPU_LS_SIZE - 1)); return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; }

int nat_fall(int why) { g_nat_fall[why]++; return 0; }
}  // namespace

/* The per-vertex term: Edge's point-light pass, done natively.
 *
 * The game passes a light list (parameter block +0x38 = EA, +0x3C = count) of
 * 32-byte records: position x, y, z and a falloff exponent p; colour r, g, b
 * and the radius R. Edge (reconstructed from the job module; tools/edge-re):
 *   - positions are the decoded records (int16 * scale + offset), normals the
 *     packed x11y11z10 at +6; with parameter block +0x30 bit 1 set both go
 *     to world space through the context's 3x4 matrix (+0xA0, columns) and
 *     the normal is renormalised;
 *   - lights whose sphere misses the job's vertex bounding box are dropped;
 *   - per vertex and light, with d the distance and L the unit direction:
 *       acc += colour * max(N.L, 0) * max(1 - d/R, 0)^p
 *     For p != 1 Edge's direction is normalised per lane: component k is
 *     divided by the length of components k, k+1, k+2 of (L - P, p - 1).
 *     Kept as Edge does it: it is what the game has always looked like.
 *   - encoded with a shared exponent: e = the float exponent of the largest
 *     channel, rgb = channel * 2^(134 - e) (largest in 128..255), a = e + 2;
 *     no light at all is ff ff ff 00.
 * Matches the captures to the bit for 5,413 of 5,538 lit vertices, within one
 * step for the rest (the SPU's reciprocal estimates). */
extern "C" uint32_t sys_memory_host_allocate(uint32_t size);
extern "C" int32_t cellGcmMapMainMemoryHost(uint32_t ea, uint32_t size, uint32_t* io_out);
namespace {
constexpr uint32_t kTermRing = 16u << 20;
std::atomic<uint32_t> g_term_ea{0}, g_term_io{0}, g_term_head{0};
std::once_flag g_term_once;
std::atomic<unsigned long long> g_term_lit, g_term_const;

inline float ls_f(const spu_context* c, uint32_t a) { uint32_t u = ls_be(c, a); float f; memcpy(&f, &u, 4); return f; }
inline float vm_f(uint32_t ea) { const uint8_t* q = vm_base + ea; uint32_t u = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; float f; memcpy(&f, &u, 4); return f; }
inline float snorm_ps3(uint32_t c, int bits) {
    int v = (int)c; if (v & (1 << (bits - 1))) v -= 1 << bits;
    return (2.0f * (float)v + 1.0f) / (float)((1 << bits) - 1);
}

/* Space for n bytes of term in the RSX-visible ring; returns the guest EA (0 if
 * none) and its IO offset. The ring is far larger than a frame's worth, and
 * the RSX is at most a frame or two behind. */
uint32_t term_alloc(uint32_t n, uint32_t* io)
{
    std::call_once(g_term_once, [] {
        const uint32_t ea = sys_memory_host_allocate(kTermRing);
        uint32_t o = 0;
        if (ea && cellGcmMapMainMemoryHost(ea, kTermRing, &o) == 0) { g_term_io = o; g_term_ea = ea; }
        fprintf(stderr, "[edge-native] term ring: ea 0x%08X io 0x%08X\n", g_term_ea.load(), g_term_io.load());
    });
    const uint32_t base = g_term_ea.load();
    if (!base) return 0;
    n = (n + 127u) & ~127u;
    uint32_t h = g_term_head.load(), off, nh;
    do {
        off = h + n > kTermRing ? 0 : h;
        nh = off + n;
    } while (!g_term_head.compare_exchange_weak(h, nh));
    *io = g_term_io.load() + off;
    return base + off;
}

struct Light { float x, y, z, p, r, g, b, inv_r; };

}  // namespace

/* Computes the term into out (nv * 4 bytes). Returns false if no vertex is lit. */
bool hdfury_edge_light(const EdgeLightIn& in, uint8_t* out)
{
    const uint32_t lea = in.light_ea, ln = in.light_n, nv = in.nv, stride = in.stride;
    if (!lea || !ln || ln > 64 || lea >= 0x40000000u) return false;
    const bool world = in.world;
    const float* sc = in.scale; const float* of = in.offset;
    const float (*M)[4] = in.M;
    static thread_local std::vector<float> pn;
    pn.resize((size_t)nv * 6);
    float lo[3] = {  3e38f,  3e38f,  3e38f }, hi[3] = { -3e38f, -3e38f, -3e38f };
    for (uint32_t i = 0; i < nv; i++) {
        const uint8_t* v = in.verts + (size_t)stride * i;
        float P[3], N[3];
        for (int a = 0; a < 3; a++) {
            const int16_t q = (int16_t)(v[2 * a] << 8 | v[2 * a + 1]);
            P[a] = (float)q * sc[a] + of[a];
        }
        const uint32_t w = (uint32_t)v[6] << 24 | (uint32_t)v[7] << 16 | (uint32_t)v[8] << 8 | v[9];
        N[0] = snorm_ps3(w & 0x7FF, 11); N[1] = snorm_ps3((w >> 11) & 0x7FF, 11); N[2] = snorm_ps3(w >> 22, 10);
        float* o = &pn[(size_t)i * 6];
        if (world) {
            float l2 = 0;
            for (int r = 0; r < 3; r++) {
                o[r] = M[r][0] * P[0] + M[r][1] * P[1] + M[r][2] * P[2] + M[r][3];
                o[3 + r] = M[r][0] * N[0] + M[r][1] * N[1] + M[r][2] * N[2];
                l2 += o[3 + r] * o[3 + r];
            }
            const float k = l2 > 0 ? 1.0f / sqrtf(l2) : 0.0f;
            o[3] *= k; o[4] *= k; o[5] *= k;
        } else {
            o[0] = P[0]; o[1] = P[1]; o[2] = P[2]; o[3] = N[0]; o[4] = N[1]; o[5] = N[2];
        }
        for (int a = 0; a < 3; a++) { lo[a] = fminf(lo[a], o[a]); hi[a] = fmaxf(hi[a], o[a]); }
    }
    Light L[64]; unsigned nl = 0;
    for (uint32_t k = 0; k < ln; k++) {
        const uint32_t e = lea + 32 * k;
        Light l = { vm_f(e), vm_f(e + 4), vm_f(e + 8), vm_f(e + 12), vm_f(e + 16), vm_f(e + 20), vm_f(e + 24), vm_f(e + 28) };
        const float R = l.inv_r;
        if (!(R > 0)) continue;
        const float c[3] = { l.x, l.y, l.z };
        float d2 = 0;
        for (int a = 0; a < 3; a++) {
            const float q = fabsf(c[a] - (lo[a] + hi[a]) * 0.5f) - (hi[a] - lo[a]) * 0.5f;
            if (q > 0) d2 += q * q;
        }
        if (d2 > R * R) continue;
        l.inv_r = 1.0f / R;
        L[nl++] = l;
    }
    if (!nl) return false;
    bool any = false;
    for (uint32_t i = 0; i < nv; i++) {
        const float* o = &pn[(size_t)i * 6];
        float acc[3] = { 0, 0, 0 };
        for (unsigned k = 0; k < nl; k++) {
            const Light& l = L[k];
            const float dx = l.x - o[0], dy = l.y - o[1], dz = l.z - o[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (!(d2 > 0)) continue;
            const float d = sqrtf(d2);
            float att = 1.0f - l.inv_r * d;
            if (att <= 0) continue;
            float ndl;
            if (l.p == 1.0f) {
                ndl = (o[3] * dx + o[4] * dy + o[5] * dz) / d;
            } else {
                const float dw = l.p - 1.0f, w2 = dw * dw;
                const float sx = dx * dx, sy = dy * dy, sz = dz * dz;
                ndl = o[3] * dx / sqrtf(sx + sy + sz) + o[4] * dy / sqrtf(sy + sz + w2) + o[5] * dz / sqrtf(sz + w2 + sx);
                att = powf(att, l.p);
            }
            if (ndl <= 0) continue;
            const float f = ndl * att;
            acc[0] += l.r * f; acc[1] += l.g * f; acc[2] += l.b * f;
        }
        uint8_t* t = out + 4 * i;
        const float m = fmaxf(acc[0], fmaxf(acc[1], acc[2]));
        if (!(m > 1e-10f)) { t[0] = t[1] = t[2] = 0xFF; t[3] = 0; continue; }
        any = true;
        uint32_t mb; memcpy(&mb, &m, 4);
        const int e = (int)((mb >> 23) & 0xFF);
        const float s = ldexpf(256.0f, 126 - e);
        for (int a = 0; a < 3; a++) {
            const float v = acc[a] * s + 0.5f;
            t[a] = v >= 255.0f ? 255 : v <= 0 ? 0 : (uint8_t)v;
        }
        t[3] = (uint8_t)(e + 2 > 255 ? 255 : e + 2);
    }
    return any;
}

uint32_t hdfury_edge_term_alloc(uint32_t n, uint32_t* io) { return term_alloc(n, io); }

namespace {
/* The in-job inputs: Edge's context (cx) and parameter block (blk) in local
 * store, the decoded records at r82. */
bool edge_light(const spu_context* ctx, uint32_t cx, uint32_t blk, uint32_t nv, uint8_t* out)
{
    EdgeLightIn in{};
    in.light_ea = ls_be(ctx, blk + 0x38); in.light_n = ls_be(ctx, blk + 0x3C);
    in.stride = ls_be(ctx, blk + 0x34); in.nv = nv;
    in.world = (ls_be(ctx, blk + 0x30) & 2) != 0;
    for (int a = 0; a < 3; a++) { in.scale[a] = ls_f(ctx, blk + 0x10 + 4 * a); in.offset[a] = ls_f(ctx, blk + 0x20 + 4 * a); }
    for (int r = 0; r < 3; r++) for (int c = 0; c < 4; c++) in.M[r][c] = ls_f(ctx, cx + 0xA0 + 16 * r + 4 * c);
    const uint32_t src = ctx->gpr[82]._u32[0] & (SPU_LS_SIZE - 1);
    static thread_local std::vector<uint8_t> vb;
    vb.resize((size_t)in.stride * nv + 16);
    for (size_t i = 0; i < (size_t)in.stride * nv; i++) vb[i] = ctx->ls[(src + i) & (SPU_LS_SIZE - 1)];
    in.verts = vb.data();
    return hdfury_edge_light(in, out);
}
}  // namespace

/* HDFURY_EDGE_VERIFY=1: every job runs lifted; the native hole is built but
 * not written, and compared at the thread's next job with what Edge wrote. */
namespace {
int g_verify = 0;
std::atomic<unsigned long long> g_ver_ok, g_ver_bad;
std::atomic<int> g_ver_logged{0};
thread_local uint32_t t_ver_hole = 0, t_ver_n = 0, t_ver_kind = 0, t_ver_w[80];
// semantic comparison: the triangles drawn, the term bytes
thread_local uint32_t t_ver_ln = 0, t_ver_fl = 0, t_ver_tea = 0, t_ver_iea = 0, t_ver_ni = 0, t_ver_nv = 0;
thread_local std::vector<uint8_t> t_ver_term;
std::atomic<unsigned long long> g_ver_tri_diff, g_ver_term_diff, g_ver_term_near, g_ver_unparsed;
inline uint32_t vm_be(uint32_t ea) { const uint8_t* q = vm_base + ea; return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; }
void edge_verify_check()
{
    if (!t_ver_hole) return;
    const uint32_t hole = t_ver_hole; t_ver_hole = 0;
    /* walk Edge's commands */
    uint32_t ioff = 0, toff = 0, tfmt = 0, prim = 0; bool got_idx = false, done = false;
    std::vector<uint32_t> ranges;
    for (unsigned i = 0; i < 64 && !done; ) {
        const uint32_t h = vm_be(hole + 4 * i);
        if (h == 0) { i++; continue; }
        const uint32_t cnt = (h >> 18) & 0x7FF, m = h & 0xFFFC; const bool ni_ = (h & 0x40000000u) != 0;
        if (h & 0xA0000003u) {
            if (g_ver_unparsed.fetch_add(1) < 6) {
                fprintf(stderr, "[edge-verify] unparsed at word %u:", i);
                for (unsigned q = 0; q < 24; q++) fprintf(stderr, " %08X", vm_be(hole + 4 * q));
                fprintf(stderr, "%c", 10);
            }
            return;
        }
        for (uint32_t a = 0; a < cnt; a++) {
            const uint32_t v = vm_be(hole + 4 * (i + 1 + a)), mm = ni_ ? m : m + 4 * a;
            if (mm == 0x181C) { ioff = v; got_idx = true; }
            else if (mm == 0x1808) { if (v == 0 && prim) done = true; else prim = v; }
            else if (mm == 0x1824) ranges.push_back(v);
            else if (mm >= 0x1680 && mm < 0x16C0) toff = v;
            else if (mm >= 0x1740 && mm < 0x1780) tfmt = v;
        }
        i += 1 + cnt;
    }
    bool ok = true;
    if (!got_idx || prim != 5) {
        if (g_ver_unparsed.fetch_add(1) < 6) {
            fprintf(stderr, "[edge-verify] incomplete (idx %d prim %u):", (int)got_idx, prim);
            for (unsigned q = 0; q < 24; q++) fprintf(stderr, " %08X", vm_be(hole + 4 * q));
            fprintf(stderr, "%c", 10);
        }
        return;
    }
    /* Edge's triangles vs the game's list */
    {
        uint32_t k = 0;
        for (uint32_t r : ranges) {
            const uint32_t first = r & 0xFFFFFF, c = (r >> 24) + 1;
            for (uint32_t q = 0; q < c; q++, k++) {
                const uint32_t e = 0x40000000u + (ioff & 0x7FFFFFFF) + 2 * (first + q);
                const uint16_t ev = (uint16_t)(vm_base[e] << 8 | vm_base[e + 1]);
                const uint32_t g = t_ver_iea + 2 * k;
                const uint16_t gv = k < t_ver_ni ? (uint16_t)(vm_base[g] << 8 | vm_base[g + 1]) : 0xFFFF;
                if (ev != gv) ok = false;
            }
        }
        if (k != t_ver_ni) ok = false;
        if (!ok) g_ver_tri_diff++;
    }
    /* Edge's term vs ours */
    bool tok = true, tnear = true;
    if (!t_ver_term.empty() && tfmt == 0x444 && (toff & 0x80000000u)) {
        const uint8_t* et = vm_base + 0x40000000u + (toff & 0x7FFFFFFF);
        for (uint32_t i = 0; i < 4 * t_ver_nv; i++) {
            const int d = (int)et[i] - (int)t_ver_term[i];
            if (d) { tok = false; if (d > 1 || d < -1) tnear = false; }
        }
        if (!tok) (tnear ? g_ver_term_near : g_ver_term_diff)++;
        static std::atomic<int> tl{0};
        if (!tnear && tl.fetch_add(1) < 6) {
            unsigned shown = 0, nd = 0, nlit_e = 0, nlit_n = 0;
            for (uint32_t v = 0; v < t_ver_nv; v++) {
                const uint8_t* a = et + 4 * v; const uint8_t* b = &t_ver_term[4 * v];
                if (!(a[0] == 255 && a[1] == 255 && a[2] == 255 && a[3] == 0)) nlit_e++;
                if (!(b[0] == 255 && b[1] == 255 && b[2] == 255 && b[3] == 0)) nlit_n++;
                if (memcmp(a, b, 4)) nd++;
            }
            char buf[1200]; int k = snprintf(buf, sizeof buf, "[edge-verify] term: nv %u, %u differ, lit edge %u native %u, lights %u flags %u:", t_ver_nv, nd, nlit_e, nlit_n, t_ver_ln, t_ver_fl);
            for (uint32_t v = 0; v < t_ver_nv && shown < 8 && k < 1100; v++) {
                const uint8_t* a = et + 4 * v; const uint8_t* b = &t_ver_term[4 * v];
                if (memcmp(a, b, 4)) { k += snprintf(buf + k, sizeof buf - k, " v%u %02X%02X%02X%02X/%02X%02X%02X%02X", v, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]); shown++; }
            }
            fprintf(stderr, "%s%c", buf, 10);
        }
    }
    (ok && tnear ? g_ver_ok : g_ver_bad)++;
    if ((!ok || !tnear) && g_ver_logged.fetch_add(1) < 12)
        fprintf(stderr, "[edge-verify] kind %u: triangles %s, term %s (ni %u, %zu ranges)" "\n", t_ver_kind,
                ok ? "same" : "DIFFER", tok ? "same" : tnear ? "within 1" : "DIFFER", t_ver_ni, ranges.size());
}
}  // namespace

static int edge_native(spu_context* ctx)
{
    if (g_nat == 0) return 0;
    if (g_nat < 0) {
        const char* e = getenv("HDFURY_EDGE_NATIVE");
        const char* v = getenv("HDFURY_EDGE_VERIFY");
        g_verify = v && *v == '1';
        g_nat = !(e && *e == '0') || g_verify;   /* on by default; HDFURY_EDGE_NATIVE=0 runs Edge lifted */
        if (!g_nat) return 0;
        g_spu_get_observer = edge_get_observe;
        g_nat_last = std::chrono::steady_clock::now();
        fprintf(stderr, "[edge-native] on: Edge jobs write their holes and vertex light natively\n");
    }
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - g_nat_last >= std::chrono::seconds(5)) {
            std::lock_guard<std::mutex> lock(g_nat_mu);
            if (now - g_nat_last >= std::chrono::seconds(5)) {
                g_nat_last = now;
                fprintf(stderr, "[edge-native] %llu jobs native (%llu lit, %llu unlit term); lifted: %llu no index GET, %llu address, %llu hole too small, %llu stride, %llu other\n",
                        g_nat_done.load(), g_term_lit.load(), g_term_const.load(), g_nat_fall[0].load(), g_nat_fall[1].load(), g_nat_fall[2].load(),
                        g_nat_fall[3].load(), g_nat_fall[4].load());
                if (g_verify) fprintf(stderr, "[edge-verify] %llu same, %llu differ (triangles %llu, term %llu, term within 1 %llu, unparsed %llu)\n", g_ver_ok.load(), g_ver_bad.load(), g_ver_tri_diff.load(), g_ver_term_diff.load(), g_ver_term_near.load(), g_ver_unparsed.load());
                fprintf(stderr, "[edge-native] kinds (flags*16 + stride class*2 + term):");
                for (int k = 0; k < 128; k++) if (g_nat_kind[k]) fprintf(stderr, " %d:%llu", k, g_nat_kind[k].load());
                fprintf(stderr, "\n");
            }
        }
    }
    if (g_verify) edge_verify_check();
    const uint32_t cx = ctx->gpr[88]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t blk = ctx->gpr[84]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t ni = ((uint32_t)ctx->ls[cx + 10] << 8) | ctx->ls[cx + 11];
    const uint32_t hole_bytes = (uint32_t)ctx->ls[cx + 1] * 16u;
    const uint32_t hole = ls_be(ctx, blk + 4);
    const uint32_t stride = ls_be(ctx, blk + 0x34);
    const int term = ls_be(ctx, blk + 0x38) != 0;
    if (!ni || ni % 3) return nat_fall(4);
    {   /* which kinds of job (parameter block +0x30, stride, term) -- diagnostic */
        const uint32_t fl = ls_be(ctx, blk + 0x30);
        const unsigned k = (fl & 7) * 16 + (stride & 15) * 0 + (stride == 14 ? 0 : stride == 18 ? 1 : stride == 22 ? 2 : 3) * 2 + (unsigned)term;
        if (k < 128) g_nat_kind[k]++;
        static int skip = -2;
        if (skip == -2) { const char* e = getenv("HDFURY_EDGE_NATIVE_SKIP"); skip = e ? atoi(e) : -1; }
        if (skip >= 0 && ((int)k == skip || (skip >= 1000 && (int)(fl & 7) == skip - 1000))) return nat_fall(5);
    }
    /* The term's attribute slot: as the game's term callback (0x41A8) finds
     * it, the index of the attribute ID 0x868F8229 in the job's 16-entry
     * attribute table (parameter block +0x40). Main-pass jobs put it after
     * the record's own attributes (slot 3/4/5 for strides 14/18/22); shadow
     * re-draws of the same meshes put it elsewhere (slot 4 for 22-byte
     * track records), so the stride alone is not enough. */
    int slot = -1;
    for (int k = 0; k < 16; k++)
        if (ls_be(ctx, blk + 0x40 + 4u * (uint32_t)k) == 0x868F8229u) { slot = k; break; }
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
    const uint8_t* term_ptr = nullptr; uint32_t term_bytes = 0;
    if (term) {
        const uint32_t nv = ((uint32_t)ctx->ls[cx + 8] << 8) | ctx->ls[cx + 9];
        static thread_local std::vector<uint8_t> tb;
        tb.resize((size_t)nv * 4 + 16);
        uint32_t tio = 0, tea = 0;
        static int force_array = -1;
        if (force_array < 0) { const char* e = getenv("HDFURY_EDGE_TERM_ARRAY"); force_array = e && *e == '1'; }
        bool lit = nv && edge_light(ctx, cx, blk, nv, tb.data());
        if (!lit && force_array && nv) {
            for (uint32_t i = 0; i < nv; i++) { tb[4 * i] = tb[4 * i + 1] = tb[4 * i + 2] = 0xFF; tb[4 * i + 3] = 0; }
            lit = true;
        }
        if (lit && (tea = term_alloc(nv * 4, &tio)) != 0) {
            memcpy(vm_base + tea, tb.data(), (size_t)nv * 4);
            t_ver_tea = tea;
            term_ptr = vm_base + tea; term_bytes = nv * 4;
            w[n++] = (1u << 18) | (0x1740u + 4u * (uint32_t)slot); w[n++] = 0x444;   /* ubyte x4, stride 4 */
            w[n++] = (1u << 18) | (0x1680u + 4u * (uint32_t)slot); w[n++] = 0x80000000u | tio;
            g_term_lit++;
        } else {
            w[n++] = (1u << 18) | (0x1740u + 4u * (uint32_t)slot); w[n++] = 0;      /* array off */
            w[n++] = (4u << 18) | (0x1C00u + 16u * (uint32_t)slot);                 /* constant  */
            w[n++] = 0x3F800000u; w[n++] = 0x3F800000u; w[n++] = 0x3F800000u; w[n++] = 0;
            g_term_const++;
        }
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
    hdfury_edge_submit_check(hole, w, n, term_ptr, term_bytes);
    if (g_verify) {
        t_ver_hole = hole; t_ver_n = n; memcpy(t_ver_w, w, 4 * n);
        t_ver_ln = ls_be(ctx, blk + 0x3C); t_ver_fl = ls_be(ctx, blk + 0x30);
        t_ver_iea = iea; t_ver_ni = ni; t_ver_nv = ((uint32_t)ctx->ls[cx + 8] << 8) | ctx->ls[cx + 9];
        t_ver_term.clear();
        if (term && w[1] == 0x444) { static thread_local std::vector<uint8_t>* dummy; (void)dummy; t_ver_term.assign(vm_base + t_ver_tea, vm_base + t_ver_tea + 4 * t_ver_nv); }
        t_ver_kind = (ls_be(ctx, blk + 0x30) & 7) * 16 + (stride == 14 ? 0 : stride == 18 ? 1 : stride == 22 ? 2 : 3) * 2 + (unsigned)term;
        return 0;
    }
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
    {   /* and the light list as main memory holds it (parameter block +0x38, +0x3C) */
        const uint32_t blk = ctx->gpr[84]._u32[0] & (SPU_LS_SIZE - 1);
        const uint32_t lea = ls_be(ctx, blk + 0x38), ln = ls_be(ctx, blk + 0x3C);
        if (lea && ln && ln <= 64) {
            snprintf(path, sizeof path, "%s_%03d.lights", g_ls_prefix, t_ls_pick);
            if (FILE* f = fopen(path, "wb")) { fwrite(vm_base + lea, 32, ln, f); fclose(f); }
        }
    }
    return 0;
}

/* Between Edge's two pre-culling calls (0x124D0 returned, 0x12600 next). */
extern "C" int hdfury_edge_phase_mid(spu_context* ctx)
{
    if (t_ls_pick < 0) return 0;
    std::lock_guard<std::mutex> lock(g_ls_mu);
    ls_write(ctx, t_ls_pick, ".mid.ls");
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
