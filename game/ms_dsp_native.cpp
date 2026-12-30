// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * MultiStream DSP plugins, natively (work in progress).
 *
 * The audio mixer SPU (MultiStream) loads an effect plugin into one slot at
 * LS 0x37000 when it is that plugin's turn and calls into it through function
 * pointers (bisl). Every such call reaches the runtime's indirect-branch
 * dispatch, where g_spu_branch_hook (local patch 0022) lets the port see it --
 * and, once an effect is implemented here, do the work itself and return.
 *
 * Plugins seen in a race, by their first word at LS 0x37000:
 *   0x43643C02 aux send, 0x437C5A02 I3DL2 reverb, 0x42805002 multiband compressor
 *
 * HDFURY_MSDSP_TRACE=<prefix>: count the calls by (plugin, entry) and print
 * them every 10 s; for the first 4 calls of each, write the argument registers
 * r3..r7 and the 512 bytes of local store each points at (when it does) to
 * <prefix>_<plugin>_<entry>_<n>.bin.
 */
#include <algorithm>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if !defined(__aarch64__)
#include <xmmintrin.h>
#include <pmmintrin.h>
#endif

#include "spu_context.h"
#ifndef _WIN32
#include <dirent.h>
#include <sys/resource.h>
#include "win32_compat.h"
#endif

extern "C" int (*volatile g_spu_branch_hook)(spu_context*);

namespace {
constexpr int kMixerImage = 506692475;
constexpr uint32_t kSlot = 0x37000, kSlotEnd = 0x3A000;

inline uint32_t ls32(const spu_context* c, uint32_t a)
{
    const uint8_t* p = c->ls + (a & (SPU_LS_SIZE - 1));
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

std::mutex g_mu;
std::map<std::pair<uint32_t, uint32_t>, unsigned long long> g_calls;   /* (plugin word, entry) */
char g_prefix[400];
std::chrono::steady_clock::time_point g_last;

int trace_hook(spu_context* ctx)
{
    const uint32_t pc = ctx->pc;
    if ((int)ctx->image_id != kMixerImage || pc < kSlot || pc >= kSlotEnd) return 0;
    const uint32_t plugin = ls32(ctx, kSlot);
    std::lock_guard<std::mutex> lock(g_mu);
    const unsigned long long n = ++g_calls[{ plugin, pc }];
    if (n <= 4) {
        char path[520];
        snprintf(path, sizeof path, "%s_%08X_%05X_%llu.bin", g_prefix, plugin, pc, n);
        if (FILE* f = fopen(path, "wb")) {
            uint32_t regs[6];
            for (int r = 0; r < 6; r++) regs[r] = ctx->gpr[r == 5 ? 0 : 3 + r]._u32[0];   /* r3..r7, lr */
            fwrite(regs, 4, 6, f);
            for (int r = 3; r <= 7; r++) {
                const uint32_t a = ctx->gpr[r]._u32[0];
                uint8_t blk[512] = { 0 };
                if (a && a < SPU_LS_SIZE - 512) memcpy(blk, ctx->ls + a, 512);
                fwrite(blk, 1, 512, f);
            }
            fclose(f);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last >= std::chrono::seconds(10)) {
        g_last = now;
        fprintf(stderr, "[msdsp] calls into the plugin slot (plugin word, entry: count):");
        for (auto& kv : g_calls) fprintf(stderr, " %08X@%05X:%llu", kv.first.first, kv.first.second, kv.second);
        fprintf(stderr, "\n");
    }
    return 0;   /* observe only: the plugin still runs */
}

/* ---- native effects ----------------------------------------------------------
 * A plugin is recognised by the 16 header bytes at its base (the start of its
 * code segment, vaddr 0x80); its process function is base + 0x70 and is called
 * as process(r3 in, r4 out, r5 params, r6 state, r7 mixer context), returning
 * 0 in r3. Floats are big-endian in local store.
 *
 * HDFURY_MSDSP=shadow computes each implemented effect alongside the plugin and
 * compares at the next plugin call (after the plugin has written its output);
 * HDFURY_MSDSP=native does the work instead of the plugin. */
inline float lsf(const spu_context* c, uint32_t a) { const uint32_t u = ls32(c, a); float f; memcpy(&f, &u, 4); return f; }
inline void lsf_put(spu_context* c, uint32_t a, float f)
{
    uint32_t u; memcpy(&u, &f, 4);
    uint8_t* p = c->ls + (a & (SPU_LS_SIZE - 1));
    p[0] = (uint8_t)(u >> 24); p[1] = (uint8_t)(u >> 16); p[2] = (uint8_t)(u >> 8); p[3] = (uint8_t)u;
}

int g_mode = 0;   /* 0 off, 1 shadow, 2 native */

/* Soft clip (mstream_dsp_softclip): x = in * drive, then the classic piecewise
 * cubic -- 2x below 1/3, sign * (4|x| - 3x^2 - 1/3) up to 2/3, sign above --
 * times the output gain, clamped to [-1, 1]. drive/gain are the param pair for
 * the context's channel-pair index (context +0; -1 means pair 0). No state.
 * The sample count is the context's word at +44. */
void softclip(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    const int32_t pair = (int32_t)ls32(c, mctx);
    const uint32_t po = params + (pair == -1 ? 0u : (uint32_t)pair * 8u);
    const float drive = lsf(c, po), gain = lsf(c, po + 4);
    uint32_t n = ls32(c, mctx + 44) & ~3u;
    n = (n + 31u) & ~31u;   /* the plugin runs whole 32-sample blocks */
    for (uint32_t i = 0; i < n; i++) {
        const float x = lsf(c, in + 4 * i) * drive, a = fabsf(x);
        const float s = x > 0 ? 1.0f : -1.0f;
        float y = a <= (1.0f / 3.0f) ? 2.0f * x : a <= (2.0f / 3.0f) ? s * (4.0f * a - 3.0f * a * a - 1.0f / 3.0f) : s;
        y *= gain;
        out[i] = y > 1.0f ? 1.0f : y < -1.0f ? -1.0f : y;
    }
    *n_out = n;
}

/* Guest main memory, big-endian. */
extern "C" uint8_t* vm_base;
inline float vmf(uint32_t ea) { const uint8_t* q = vm_base + ea; const uint32_t u = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; float f; memcpy(&f, &u, 4); return f; }
inline void vmf_put(uint32_t ea, float f) { uint32_t u; memcpy(&u, &f, 4); uint8_t* q = vm_base + ea; q[0] = (uint8_t)(u >> 24); q[1] = (uint8_t)(u >> 16); q[2] = (uint8_t)(u >> 8); q[3] = (uint8_t)u; }

bool g_commit_state = false;   /* native mode: write the instance block back, as the plugin's PUT does */
/* Bit-exact SPU arithmetic (rv:: below) only where it is checked: shadow mode,
 * or HDFURY_MSDSP_EXACT=1. Played, the effects use plain float arithmetic --
 * round to nearest instead of the SPU's toward zero, with flush-to-zero and
 * denormals-are-zero set around them (FtzScope) as the SPU has no denormals.
 * The exact path made the mixer's round in a race ~11 ms of its 10 ms budget,
 * most of it here: the music and effects broke up. */
bool g_exact = false;

/* SPU single-precision arithmetic (Cell BE SPU ISA section 9): truncation
 * toward zero, no denormals (an exponent-0 word is zero), any zero result +0. */
namespace rv {
/* An SPU zero (biased exponent 0, whatever the fraction) is +0. */
inline float fz(float f) { uint32_t v; memcpy(&v, &f, 4); return (v & 0x7F800000u) == 0 ? 0.0f : f; }
/* Truncate s + err (s the double-rounded sum, err its exact error) to single
 * precision: toward zero, a result below 2^-126 or zero is +0. */
inline float pack(double s, double err)
{
    if (s == 0.0) { s = err; err = 0.0; }
    uint64_t q; memcpy(&q, &s, 8);
    if ((q & 0x1FFFFFFFull) == 0 && err != 0.0 && ((err < 0.0) != (s < 0.0))) q -= 1;
    q &= ~0x1FFFFFFFull;
    double t; memcpy(&t, &q, 8);
    if (std::fabs(t) < 1.1754943508222875e-38) return 0.0f;
    if (std::fabs(t) > (double)FLT_MAX) return t < 0 ? -FLT_MAX : FLT_MAX;
    return (float)t;
}
inline float sum2(double x, double y) { const double s = x + y, bb = s - x; return pack(s, (x - (s - bb)) + (y - bb)); }
inline float mul(float a, float b) { return g_exact ? pack((double)fz(a) * fz(b), 0.0) : a * b; }
inline float add(float a, float b) { return g_exact ? sum2(fz(a), fz(b)) : a + b; }
inline float fma(float a, float b, float c) { return g_exact ? sum2((double)fz(a) * fz(b), fz(c)) : a * b + c; }       /* a*b + c */
inline float fnms(float a, float b, float c) { return g_exact ? sum2(-((double)fz(a) * fz(b)), fz(c)) : c - a * b; }    /* c - a*b */
}  // namespace rv

/* The biquad core shared by the filter and parametric EQ plugins (the same SPU
 * routine in both): a direct-form-I biquad, slot k of a 384-byte instance block
 * in main memory: b0, b1, b2 at +12k, feedback c1, c2 (already negated) at
 * +100+12k, history at +0xC0/+0xC4 (input) and +0x100/+0x104 (output), +8k.
 * As the plugin does it, the whole buffer (nch channels of n, planar) runs as
 * ONE stream -- channel 1 starts from channel 0's tail -- and only the history
 * at the end of channel 0 is kept for the next block. In place is fine. */
/* n floats of local store, all zero bits? Most buses carry nothing most of
 * the time: an effect with no sound in and none remembered has none out. */
bool ls_silent(const spu_context* c, uint32_t a, uint32_t n)
{
    if (a + 4 * n > SPU_LS_SIZE) return false;
    const uint8_t* p = c->ls + a;
    uint32_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint32_t w[16], any = 0;
        memcpy(w, p + 4 * i, sizeof w);
        for (int k = 0; k < 16; k++) any |= w[k];
        if (any) return false;
    }
    for (; i < n; i++) if (ls32(c, a + 4 * i)) return false;
    return true;
}
/* Biquad k at blk remembers nothing (its last two inputs and outputs)? */
bool biquad_quiet(uint32_t blk, uint32_t k)
{
    const uint32_t h = blk + 8u * k;
    return vmf(h + 0xC0) == 0 && vmf(h + 0xC4) == 0 && vmf(h + 0x100) == 0 && vmf(h + 0x104) == 0;
}

void biquad_core(const float* in, float* out, uint32_t blk, uint32_t k, uint32_t n, uint32_t nch)
{
    const uint32_t co = blk + 12u * k, h = blk + 8u * k;
    const float b0 = vmf(co), b1 = vmf(co + 4), b2 = vmf(co + 8), c1 = vmf(co + 100), c2 = vmf(co + 104);
    float x1 = vmf(h + 0xC0), x2 = vmf(h + 0xC4), y1 = vmf(h + 0x100), y2 = vmf(h + 0x104);
    float sx1 = 0, sx2 = 0, sy1 = 0, sy2 = 0;
    if (!g_exact) {   /* the same recurrence in plain float (see g_exact) */
        for (uint32_t i = 0; i < nch * n; i++) {
            const float x = in[i];
            const float y = c2 * y2 + (c1 * y1 + (b2 * x2 + (b1 * x1 + b0 * x)));
            x2 = x1; x1 = x; y2 = y1; y1 = y;
            out[i] = y;
            if (i == n - 1) { sx1 = x1; sx2 = x2; sy1 = y1; sy2 = y2; }
        }
        if (g_commit_state) { vmf_put(h + 0xC0, sx1); vmf_put(h + 0xC4, sx2); vmf_put(h + 0x100, sy1); vmf_put(h + 0x104, sy2); }
        return;
    }
    for (uint32_t i = 0; i < nch * n; i++) {
        const float x = in[i];
        /* The plugin's fused order: v = fma(x2, b2, fma(x1, b1, x*b0)),
         * y = fma(c2, y2, fma(c1, y1, v)). Near-Nyquist poles amplify any
         * rounding difference, so keep the order. */
        const float v = rv::fma(x2, b2, rv::fma(x1, b1, rv::mul(x, b0)));
        const float y = rv::fma(c2, y2, rv::fma(c1, y1, v));
        x2 = x1; x1 = x; y2 = y1; y1 = y;
        out[i] = y;
        if (i == n - 1) { sx1 = x1; sx2 = x2; sy1 = y1; sy2 = y2; }
    }
    if (g_commit_state) { vmf_put(h + 0xC0, sx1); vmf_put(h + 0xC4, sx2); vmf_put(h + 0x100, sy1); vmf_put(h + 0x104, sy2); }
}

/* The context's buffer shape: 1024 floats or more = 2 planar channels of 512. */
inline void shape(const spu_context* c, uint32_t mctx, uint32_t* n, uint32_t* nch)
{
    const uint32_t count = ls32(c, mctx + 44);
    *nch = count > 1023 ? 2 : 1; *n = count > 1023 ? 512 : count;
}
inline void load_in(const spu_context* c, uint32_t in, float* dst, uint32_t total)
{
    for (uint32_t i = 0; i < total; i++) dst[i] = lsf(c, in + 4 * i);
}

/* Filter (mstream_dsp_filter): one biquad, slot = the context's channel-pair
 * index (-1 -> 0), instance block at params[0]. */
void filter(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    uint32_t n, nch; shape(c, mctx, &n, &nch);
    load_in(c, in, out, nch * n);
    biquad_core(out, out, ls32(c, params), (uint32_t)idx, n, nch);
    *n_out = nch * n;
}

/* Parametric EQ (mstream_dsp_para_eq): up to four biquads in series. For
 * context index idx (-1 -> 0) the instance block is params[0] + 384*(idx>>1),
 * the bands are slots 4*(idx&1) + 0..3, and the word params[1+idx] enables
 * them (bit k = band k). Band 0 reads the input; with it off the input is
 * copied and the enabled bands run in place on the output. */
void para_eq(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    uint32_t n, nch; shape(c, mctx, &n, &nch);
    const uint32_t blk = ls32(c, params) + 384u * (uint32_t)(idx >> 1), sub = 4u * (uint32_t)(idx & 1);
    const uint32_t bands = ls32(c, params + 4 + 4 * (uint32_t)idx);
    if (ls_silent(c, in, nch * n)) {
        bool quiet = true;
        for (uint32_t k = 0; k < 4; k++) if (bands & (1u << k)) quiet &= biquad_quiet(blk, sub + k);
        if (quiet) { memset(out, 0, 4 * nch * n); *n_out = nch * n; return; }
    }
    load_in(c, in, out, nch * n);
    for (uint32_t k = 0; k < 4; k++)
        if (bands & (1u << k)) biquad_core(out, out, blk, sub + k, n, nch);
    *n_out = nch * n;
}


/* Multiband compressor (mstream_dsp_multi_compressor and its _ variant), the
 * level-detector calls: params[1] != 0. The instance's 48-byte record for
 * context index idx (-1 -> 0) is at params[0] + 48*idx in main memory; the
 * call copies the input to the output and stores the block's RMS level in the
 * record's word 0. (params[1] == 0 is the gain stage, left to the plugin.)
 * Variant 1 measures complex bins [w1, w2] of 512 interleaved (words 1
 * and 2 of the record): 3 sum(re^2 + im^2) / 512^2; it is bypassed (output left
 * alone) when the context's word 10 is 1. Variant 2 measures all the samples.
 * A native level differs from the plugin's in the last bit or so (the SPU's
 * reciprocal and square-root estimates). */
inline uint32_t vm32(uint32_t ea);
thread_local uint32_t t_chk_ea; thread_local float t_chk_val;
inline void vmf_put_if(uint32_t ea, float f) { if (g_commit_state) vmf_put(ea, f); }   /* a stored word for the shadow check */


/* The gain stage of variant 1 (params[1] == 0). Record words: 0 level, 1-2
 * band (bins), 3 slope, 4 threshold (dB), 5 attack, 6 release (s), 7 makeup,
 * 8 gain, 9 gain x makeup. The detector levels of the bands selected by
 * params[3+idx] (of min(params[2], 8)) are averaged; above the threshold the
 * target gain is 10^((thr + (L - thr) slope) / 20) / level, else 1; the gain
 * moves toward it by at most 2 d (512/48000 s) / time per block (attack when
 * falling, release when rising), floored at 1e-5. The block is scaled by
 * gain x makeup where the plugin's lane label (16 per 32 samples, 0,0,1,1
 * across each quad) falls in the band; elsewhere it passes unchanged. */
inline float f32bits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
void mcomp_gain(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    if (ls32(c, mctx + 40) == 1) { *n_out = ~0u; return; }
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    const uint32_t base = ls32(c, params), rec = base + 48u * (uint32_t)idx;
    const float floor_gain = powf(10.0f, -100.0f / 20.0f);
    uint32_t nb = ls32(c, params + 8); if ((int32_t)nb > 8) nb = 8;
    const uint32_t mask = ls32(c, params + 12 + 4 * (uint32_t)idx);
    float sum = 0; uint32_t cnt = 0;
    for (uint32_t k = 0; k < nb; k++) if (mask >> k & 1) { cnt++; sum += vmf(base + 48 * k); }
    const float avg = cnt ? sum / (float)cnt : sum;
    const float lvl = avg != 0.0f ? 20.0f * log10f(avg) : NAN;
    const float thr = vmf(rec + 16);
    float target = 1.0f;
    if (lvl > thr && avg > 0.0f) target = powf(10.0f, fmaf(lvl - thr, vmf(rec + 12), thr) / 20.0f) / avg;
    float prev = vmf(rec + 32);
    const float d = target - prev;
    if (floor_gain > prev) { prev = floor_gain; vmf_put_if(rec + 32, prev); }
    const float tclamp = floor_gain > target ? floor_gain : target;
    const float block = f32bits(0x3C2EC33Eu);   /* 512/48000 */
    float step = d;
    if (prev > tclamp) {   /* falling: attack */
        const float t = vmf(rec + 20);
        if (t > 0) { const float m = 2.0f * (d * (block / t)); step = m > d ? m : d; }
    } else {               /* rising: release */
        const float t = vmf(rec + 24);
        if (t > 0) { const float m = 2.0f * (d * (block / t)); step = d > m ? m : d; }
    }
    const float g = step + prev;
    const float gm = vmf(rec + 28) * g;
    vmf_put_if(rec + 32, g);
    vmf_put_if(rec + 36, gm);
    const int32_t lo = (int32_t)vm32(rec + 4), hi = (int32_t)vm32(rec + 8);
    const bool quiet = ls_silent(c, in, 1024);
    if (quiet) memset(out, 0, 4096);
    for (uint32_t i = 0; i < 1024 && !quiet; i++) {
        const int32_t label = (int32_t)(16 * (i >> 5) + ((i >> 1) & 1));
        const float x = lsf(c, in + 4 * i);
        out[i] = (label >= lo && label <= hi) ? x * gm : x;
    }
    *n_out = 1024;
    t_chk_ea = rec + 36; t_chk_val = gm;
}

void mcomp_level(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out, int variant)
{
    t_chk_ea = 0;
    if (ls32(c, params + 4) == 0) { if (variant == 1) mcomp_gain(c, in, params, mctx, out, n_out); else *n_out = ~0u; return; }
    if (variant == 1 && ls32(c, mctx + 40) == 1) { *n_out = 0; return; }
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    const uint32_t rec = ls32(c, params) + 48u * (uint32_t)idx;
    float level;
    if (variant == 1) {
        const int32_t lo = (int32_t)vm32(rec + 4), hi = (int32_t)vm32(rec + 8);
        float acc[4] = { 0, 0, 0, 0 };
        const bool quiet = ls_silent(c, in, 1024);
        if (quiet) memset(out, 0, 4096);
        for (uint32_t i = 0; i < 1024 && !quiet; i++) {
            const float x = lsf(c, in + 4 * i);
            out[i] = x;
            if ((i & 31) == 0 && ((int32_t)(i >> 1) > hi || (int32_t)(i >> 1) + 23 < lo)) {   /* a step of none of its bins */
                for (uint32_t k = 1; k < 32; k++) out[i + k] = lsf(c, in + 4 * (i + k));
                i += 31;
                continue;
            }
            /* The bin each sample counts as, as the plugin's software-pipelined
             * loop labels them: 32 samples (16 complex bins) per step, but from
             * the second step on, its last 16 samples carry the next step's
             * labels -- bins 16k+8..16k+15 count as 16k+16..16k+23. */
            const uint32_t step = i >> 5, q = (i >> 2) & 7;
            const int32_t bin = (int32_t)((step == 0 || q < 4 ? 16 * step + 2 * q : 16 * step + 16 + 2 * (q - 4)) + ((i >> 1) & 1));
            if (bin >= lo && bin <= hi) acc[i & 3] = rv::fma(rv::mul(x, x), 3.0f, acc[i & 3]);
        }
        level = sqrtf(((acc[0] + acc[2]) + (acc[1] + acc[3])) / 262144.0f);
        *n_out = 1024;
    } else {
        const uint32_t count = ls32(c, mctx + 44) & ~3u;
        float acc[16] = {};
        for (uint32_t i = 0; i < count; i++) { const float x = lsf(c, in + 4 * i); out[i] = x; acc[i & 15] = rv::fma(x, x, acc[i & 15]); }
        float lane[4];
        for (int l = 0; l < 4; l++) lane[l] = (acc[l] + acc[4 + l]) + (acc[8 + l] + acc[12 + l]);
        level = count ? sqrtf(((lane[0] + lane[2]) + (lane[1] + lane[3])) / (float)count) : 0.0f;
        *n_out = count;
    }
    if (g_commit_state) vmf_put(rec, level);
    t_chk_ea = rec; t_chk_val = level;
}
void mcomp1(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out) { mcomp_level(c, in, params, mctx, out, n_out, 1); }
void mcomp2(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out) { mcomp_level(c, in, params, mctx, out, n_out, 2); }

struct Plugin { uint32_t hdr[4]; uint32_t process; const char* name; void (*fn)(const spu_context*, uint32_t, uint32_t, uint32_t, float*, uint32_t*); };
/* aux return: a bus gets back what the voices sent it. params: its block in
 * main memory -- a slot buffer's address at +20 and a gain at +52, a word a
 * channel. out = in * gain + slot, and the slot is left cleared for the next
 * round (its first count samples; the plugin's DMA is 4 KB in, count out).
 * r6 is the plugin's copy of the slot; the mixer's context counts the bytes
 * moved, in at +32 and out at +36. */
void aux_return(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    const uint32_t blk = ls32(c, params), count = ls32(c, mctx + 44), slot = vm32(blk + 20 + 4 * (uint32_t)idx);
    const uint32_t copy = c->gpr[6]._u32[0] & (SPU_LS_SIZE - 1), n = (((count >> 2) + 15u) & ~15u) * 4u;
    if ((int32_t)count < 4 || n > 1024 || !slot || (slot & 15) || copy + 4096 > SPU_LS_SIZE) { *n_out = ~0u; return; }
    const float gain = vmf(blk + 52 + 4 * (uint32_t)idx);
    for (uint32_t i = 0; i < n; i++) out[i] = rv::fma(lsf(c, in + 4 * i), gain, vmf(slot + 4 * i));
    *n_out = n;
    if (!g_commit_state) return;
    uint8_t* const ls = const_cast<uint8_t*>(c->ls);
    memcpy(ls + copy, vm_base + slot, 4096);
    memset(ls + copy, 0, 4 * n);
    memcpy(vm_base + slot, ls + copy, 4 * count);
    auto add = [&](uint32_t a, uint32_t v) { v += ls32(c, a); ls[a] = (uint8_t)(v >> 24); ls[a + 1] = (uint8_t)(v >> 16); ls[a + 2] = (uint8_t)(v >> 8); ls[a + 3] = (uint8_t)v; };
    add(mctx + 32, 128 + 4096);
    add(mctx + 36, 4 * count);
}

/* Flanger (the 0x890-byte plugin at EBOOT 0x6B8580): the sound over itself, a
 * little late, by a delay that a slow sine sweeps. The game puts it on at a
 * Zone's zone change; interpreted it took over half a core and the mixer lost
 * two blocks in five.
 *
 * 1024 samples in 16 steps of 64. Each step, with p the plugin's block in main
 * memory (32 bytes a channel: rate, -, low, high, feedback, dry, wet):
 *   phase += rate * 2 pi * 256 / 48000 (kept under 2 pi)
 *   delay = 8 + 1016 * (low + (high - low) * (1 + sin(phase as it was)) / 2),
 *           low and high held to 0..1, no sweep if low > high
 * and each sample, over a ring of 1024:
 *   y = the ring that far back, between samples by Catmull-Rom
 *   ring = in + 1e-20 - feedback * y;  out = dry * in + wet * y
 * The state after 8 steps is what is kept (the second half is the mixer's look
 * ahead, done again next call): the ring in main memory at block + 256 + 4096 a
 * channel, the place in it and the phase in the params' local copy at +128 and
 * +160, a word a channel. The mixer's context counts the bytes moved. */
void flanger(const spu_context* c, uint32_t in, uint32_t params, uint32_t mctx, float* out, uint32_t* n_out)
{
    int32_t idx = (int32_t)ls32(c, mctx); if (idx == -1) idx = 0;
    const uint32_t blk = ls32(c, params), p = blk + 32u * (uint32_t)idx, ring_ea = blk + 256u + 4096u * (uint32_t)idx;
    const uint32_t at_w = params + 128 + 4 * (uint32_t)idx, at_ph = at_w + 32;
    if (!blk || (blk & 15) || blk >= 0xF0000000u || (uint32_t)idx > 7) { *n_out = ~0u; return; }
    const float rate = vmf(p), p_lo = vmf(p + 8), p_hi = vmf(p + 12), feedback = vmf(p + 16), dry = vmf(p + 20), wet = vmf(p + 24);
    const float lo = std::max(std::min(p_lo, 1.0f), 0.0f), sweep = lo > p_hi ? 0.0f : std::min(p_hi, 1.0f) - lo;
    const float two_pi = 6.2831850f;   /* 0x40C90FDA, as the plugin has it */
    static thread_local float ring[1024];
    for (uint32_t i = 0; i < 1024; i++) ring[i] = vmf(ring_ea + 4 * i);
    uint32_t w = ls32(c, at_w) & 1023u;
    float phase = lsf(c, at_ph);
    for (uint32_t step = 0; step < 16; step++) {
        const float s = sinf(phase);
        phase += rate * 0.033510316f;
        while (phase > two_pi) phase -= two_pi;
        const float delay = (0.5f * (1.0f + s) * sweep + lo) * 1016.0f + 8.0f;
        const float t = 1.0f - (delay - (float)(int32_t)delay);
        int32_t i0 = (int32_t)((float)(int32_t)w - delay);
        if (i0 < 0) i0 += 1024;
        for (uint32_t k = 0; k < 64; k++) {
            const float a = ring[(uint32_t)i0 & 1023u], b = ring[(uint32_t)(i0 + 1) & 1023u];
            const float d = ring[(uint32_t)(i0 + 2) & 1023u], e = ring[(uint32_t)(i0 + 3) & 1023u];
            i0++;
            const float x = lsf(c, in + 4 * (64 * step + k));
            const float y = b + t * (0.5f * (d - a) + t * ((a - 2.5f * b + 2.0f * d - 0.5f * e) + t * (0.5f * (e - a) + 1.5f * (b - d))));
            ring[w] = x + 1e-20f - feedback * y;
            out[64 * step + k] = dry * x + wet * y;
            w = (w + 1) & 1023u;
        }
        if (step == 7 && g_commit_state) {
            for (uint32_t i = 0; i < 1024; i++) vmf_put(ring_ea + 4 * i, ring[i]);
            uint8_t* const ls = const_cast<uint8_t*>(c->ls);
            auto put = [&](uint32_t a_, uint32_t v) { for (int k = 0; k < 4; k++) ls[(a_ + k) & (SPU_LS_SIZE - 1)] = (uint8_t)(v >> (24 - 8 * k)); };
            uint32_t ph; memcpy(&ph, &phase, 4);
            put(at_w, w);
            put(at_ph, ph);
            put(mctx + 32, ls32(c, mctx + 32) + 32 + 4096);
            put(mctx + 36, ls32(c, mctx + 36) + 4096);
        }
    }
    *n_out = 1024;
}

/* A plugin's entry: three words at r3 for the mixer, its functions' addresses
 * (none, or an empty one) and 1. Two compilations of the same few
 * instructions, called before nearly every process call; known by their code,
 * which has the process function's place in an ila. */
int entry_hook(spu_context* ctx)
{
    const uint32_t pc = ctx->pc;
    if (pc + 0x60 > SPU_LS_SIZE) return 0;
    auto w = [&](uint32_t k) { return ls32(ctx, pc + 4 * k); };
    const uint32_t first = w(0);
    uint32_t none, at;
    if (first == 0x40800010u) {
        if (w(1) != 0x3400018Fu || w(4) != 0x42005413u || w(5) != 0x33000092u || (w(6) & 0xFE00007Fu) != 0x4200000Du ||
            w(12) != 0x080489CFu || w(21) != 0x28820184u || w(22) != 0x35000000u) return 0;
        none = 0; at = pc + 0x18 - 0xA8;
    } else if (first == 0x42005014u) {
        if (w(1) != 0x33000093u || w(2) != 0x42004812u || w(3) != 0x3400018Fu || (w(6) & 0xFE00007Fu) != 0x4200000Du ||
            w(8) != 0x0804CA4Fu || w(22) != 0x28820184u || w(23) != 0x35000000u) return 0;
        at = pc + 8 - 0xA0; none = at + 0x90;
    } else return 0;
    const uint32_t to = ctx->gpr[3]._u32[0] & (SPU_LS_SIZE - 1), process = at + (w(6) >> 7 & 0x3FFFFu);
    if ((to & 3) || to + 12 > SPU_LS_SIZE) return 0;
    const uint32_t v[3] = { none, process, 1 };
    for (int k = 0; k < 3; k++) for (int b = 0; b < 4; b++) ctx->ls[to + 4 * k + b] = (uint8_t)(v[k] >> (24 - 8 * b));
    ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    return 1;
}

const Plugin kPlugins[] = {
    { { 0x423A8402u, 0x43429882u, 0x43554102u, 0x422E2382u }, 0x70,  "softclip", softclip },
    { { 0x4247C002u, 0x43C3EA82u, 0x43C75102u, 0x43589F82u }, 0x350, "filter",   filter },
    { { 0x420B6202u, 0x42CDF482u, 0x42F11F02u, 0x424FC782u }, 0x358, "para_eq",  para_eq },
    { { 0x42805002u, 0x43B75282u, 0x42C06D02u, 0x422D9B82u }, 0xA98, "mcomp",    mcomp1 },
    { { 0x420FFA02u, 0x43DFEE82u, 0x42EB9902u, 0x425B0F82u }, 0xAF0, "mcomp2",   mcomp2 },
    { { 0x432D0A02u, 0x42ED1682u, 0x43BD2B02u, 0x42352582u }, 0x70,  "aux_return", aux_return },
    { { 0x42E39202u, 0x42917C82u, 0x433A7B02u, 0x42440382u }, 0x350, "flanger",  flanger },
};

/* Shadow comparison: the native result waits until the plugin has run. */
struct Pending { int active = 0; const Plugin* p = nullptr; uint32_t out = 0, n = 0, chk_ea = 0; float chk_val = 0; std::vector<float> want, dump_in; std::vector<uint8_t> dump_blk; };
thread_local Pending t_pending;
std::mutex g_stat_mu;
struct Stat { unsigned long long calls = 0, exact = 0, close = 0, off = 0; double maxerr = 0; };
std::map<const Plugin*, Stat> g_stats;
std::map<std::string, unsigned long long> g_declined;
std::chrono::steady_clock::time_point g_stat_last;

void shadow_check(const spu_context* c)
{
    Pending& p = t_pending;
    if (!p.active) return;
    p.active = 0;
    double maxerr = 0; unsigned diff = 0;
    for (uint32_t i = 0; i < p.n; i++) {
        const double e = fabs((double)lsf(c, p.out + 4 * i) - p.want[i]);
        if (e > 0) diff++;
        if (e > maxerr) maxerr = e;
    }
    if (p.chk_ea) {   /* a word the native version stores: compare with what the plugin stored */
        const double want = p.chk_val, got = vmf(p.chk_ea);
        const double e = fabs(got - want) / (fabs(got) > 1e-6 ? fabs(got) : 1e-6) * 1e-3;   /* relative, scaled under the 1e-5 bar */
        if (e > 0) diff++;
        if (e > maxerr) maxerr = e;
        static int shown = 0;
        if (e >= 1e-5 && shown < 12) {
            shown++;
            fprintf(stderr, "[msdsp] %s level: plugin %.7g native %.7g (record words %d %d)\n", p.p->name, got, want,
                    (int)vm32(p.chk_ea + 4), (int)vm32(p.chk_ea + 8));
            /* HDFURY_MSDSP_LEVELDUMP=<file>: append lo, hi, the plugin's level and the input */
            if (const char* d = getenv("HDFURY_MSDSP_LEVELDUMP"))
                if (FILE* f = fopen(d, "ab")) {
                    const int32_t w[2] = { (int32_t)vm32(p.chk_ea + 4), (int32_t)vm32(p.chk_ea + 8) };
                    const float g = (float)got;
                    fwrite(w, 4, 2, f); fwrite(&g, 4, 1, f); fwrite(p.dump_in.data(), 4, p.dump_in.size(), f);
                    fclose(f);
                }
        }
    }
    std::lock_guard<std::mutex> lock(g_stat_mu);
    Stat& s = g_stats[p.p];
    if (maxerr >= 1e-5 && s.off == 0 && p.dump_in.size()) {
        /* HDFURY_MSDSP_DUMP=<file>: the first mismatching call's input, instance
         * block (as it was before the call) and the plugin's output. */
        if (const char* d = getenv("HDFURY_MSDSP_DUMP")) {
            if (FILE* f = fopen(d, "wb")) {
                const uint32_t n = p.n;
                fwrite(&n, 4, 1, f);
                fwrite(p.dump_in.data(), 4, n, f);
                fwrite(p.dump_blk.data(), 1, p.dump_blk.size(), f);
                for (uint32_t i = 0; i < n; i++) { float v = lsf(c, p.out + 4 * i); fwrite(&v, 4, 1, f); }
                fclose(f);
            }
        }
    }
    if (maxerr >= 1e-5 && s.off < 3) {
        uint32_t first = 0;
        while (first < p.n && fabs((double)lsf(c, p.out + 4 * first) - p.want[first]) < 1e-5) first++;
        fprintf(stderr, "[msdsp] %s mismatch: n %u, first at %u:", p.p->name, p.n, first);
        for (uint32_t i = first > 2 ? first - 2 : 0; i < p.n && i < first + 4; i++)
            fprintf(stderr, " [%u] plugin %.6g native %.6g", i, lsf(c, p.out + 4 * i), p.want[i]);
        fprintf(stderr, "\n");
    }
    s.calls++;
    if (!diff) s.exact++; else if (maxerr < 1e-5) s.close++; else s.off++;
    if (maxerr > s.maxerr) s.maxerr = maxerr;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_stat_last >= std::chrono::seconds(10)) {
        g_stat_last = now;
        for (auto& kv : g_stats)
            fprintf(stderr, "[msdsp] shadow %s: %llu calls, %llu exact, %llu within 1e-5, %llu off (max err %.3g)\n",
                    kv.first->name, kv.second.calls, kv.second.exact, kv.second.close, kv.second.off, kv.second.maxerr);
        for (auto& kv : g_declined) fprintf(stderr, "[msdsp] %s: %llu calls left to the plugin\n", kv.first.c_str(), kv.second);
    }
}


/* HDFURY_MSDSP_CAPTURE=<dir>[,<count>]: save the I3DL2 reverb's calls for
 * offline work: per call, the whole local store and the reverb's main-memory
 * instance block, before and after (cap_NNN.bin; the plugin runs as usual).
 * Header: 'RVB1', r3..r7 (in, out, params, state, ctx), instance ea, size. */
constexpr uint32_t kI3dl2Hdr[4] = { 0x437C5A02u, 0x43261A82u, 0x4358B102u, 0x438CF982u };
constexpr uint32_t kI3dl2Process = 0xC40, kI3dl2Inst = 0x27400;
struct Capture { int active = 0; FILE* f = nullptr; uint32_t ea = 0; };
thread_local Capture t_cap;
int g_cap_left = -1, g_cap_skip = 0; std::string g_cap_dir; int g_cap_seq = 0;

void capture_after(const spu_context* c)
{
    if (!t_cap.active) return;
    t_cap.active = 0;
    fwrite(c->ls, 1, SPU_LS_SIZE, t_cap.f);
    fwrite(vm_base + t_cap.ea, 1, kI3dl2Inst, t_cap.f);
    fclose(t_cap.f); t_cap.f = nullptr;
}

void capture_before(const spu_context* c)
{
    if (g_cap_left < 0) {
        g_cap_left = 0;
        if (const char* e = getenv("HDFURY_MSDSP_CAPTURE")) {
            g_cap_dir = e; g_cap_left = 40;
            const size_t comma = g_cap_dir.find(',');
            if (comma != std::string::npos) {
                g_cap_left = atoi(g_cap_dir.c_str() + comma + 1);
                const size_t c2 = g_cap_dir.find(',', comma + 1);   /* ,<skip>: calls to let pass first */
                if (c2 != std::string::npos) g_cap_skip = atoi(g_cap_dir.c_str() + c2 + 1);
                g_cap_dir.resize(comma);
            }
        }
    }
    if (g_cap_left <= 0) return;
    const uint32_t pc = c->pc;
    if (pc < kSlot + kI3dl2Process) return;
    const uint32_t base = pc - kI3dl2Process;
    for (int k = 0; k < 4; k++) if (ls32(c, base + 4u * (uint32_t)k) != kI3dl2Hdr[k]) return;
    uint32_t r[5]; for (int k = 0; k < 5; k++) r[k] = c->gpr[3 + k]._u32[0] & (SPU_LS_SIZE - 1);
    if (g_cap_skip > 0) { g_cap_skip--; return; }
    int32_t idx = (int32_t)ls32(c, r[4]); if (idx == -1) idx = 0;
    const uint32_t ea = ls32(c, r[2]) + kI3dl2Inst * (uint32_t)idx;
    /* Start at an audible call, then follow that one instance. */
    static uint32_t follow = 0;
    if (!follow) {
        bool loud = false;
        for (uint32_t i = 0; i < 1024 && !loud; i++) if (ls32(c, r[0] + 4 * i) & 0x7FFFFFFFu) loud = true;
        if (!loud) return;
        follow = ea;
    }
    if (ea != follow) return;
    char path[512]; snprintf(path, sizeof path, "%s/cap_%03d.bin", g_cap_dir.c_str(), g_cap_seq++);
    FILE* f = fopen(path, "wb");
    if (!f) { g_cap_left = 0; return; }
    const uint32_t hdr[8] = { 0x31425652u, r[0], r[1], r[2], r[3], r[4], ea, kI3dl2Inst };
    fwrite(hdr, 4, 8, f);
    fwrite(c->ls, 1, SPU_LS_SIZE, f);
    fwrite(vm_base + ea, 1, kI3dl2Inst, f);
    t_cap.active = 1; t_cap.f = f; t_cap.ea = ea;
    if (--g_cap_left == 0) fprintf(stderr, "[msdsp] capture done (%d calls)\n", g_cap_seq);
}


/* I3DL2 reverb, silence fast path. The reverb's instance (0x27400 bytes at
 * params[0] + 0x27400*idx in main memory) is a header and parameter words
 * around its delay memory: a 5312-sample ring at +0xE0 (position at +0x10), a
 * 14912-sample ring at +0x53E0 (position at +0x08), eight feedback lines
 * (positions at +0x13D00, lengths at +0x13D20) and four allpasses (position
 * and length+1 at +0x23E00, +0x24780, +0x25100, +0x25A80). In a race most of
 * its instances run on silence with empty delay memory, where the whole call
 * is: output zeros, advance every position by the block length. */
constexpr uint32_t kRvbParamRanges[][2] = {
    { 0, 0xE0 }, { 0x13CE0, 0x13DC0 }, { 0x23E00, 0x23E10 }, { 0x24780, 0x24790 }, { 0x25100, 0x25110 }, { 0x25A80, 0x25A90 } };
constexpr uint32_t kRvbAllpass[4] = { 0x23E00, 0x24780, 0x25100, 0x25A80 };

inline uint32_t vm32(uint32_t ea) { const uint8_t* q = vm_base + ea; return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; }
inline void vm32_put(uint32_t ea, uint32_t v) { uint8_t* q = vm_base + ea; q[0] = (uint8_t)(v >> 24); q[1] = (uint8_t)(v >> 16); q[2] = (uint8_t)(v >> 8); q[3] = (uint8_t)v; }

/* Delay memory all zero (everything outside the parameter words). */
bool rvb_memory_silent(uint32_t ea)
{
    const uint8_t* m = vm_base + ea;
    uint32_t at = 0;
    for (const auto& r : kRvbParamRanges) {
        for (uint32_t o = at; o < r[0]; o += 8) { uint64_t v; memcpy(&v, m + o, 8); if (v) return false; }
        at = r[1];
    }
    for (uint32_t o = at; o < kI3dl2Inst; o += 8) { uint64_t v; memcpy(&v, m + o, 8); if (v) return false; }
    return true;
}

/* The position updates of a silent call, applied to the instance at ea. */
void rvb_advance(uint32_t ea, uint32_t n)
{
    auto adv = [&](uint32_t off, uint32_t mod) { if (mod) vm32_put(ea + off, (vm32(ea + off) + n) % mod); };
    adv(0x08, 14912);
    adv(0x10, 5312);
    for (uint32_t k = 0; k < 8; k++) adv(0x13D00 + 4 * k, vm32(ea + 0x13D20 + 4 * k));
    /* An allpass position runs 1..L-1 (L the stored word): it wraps only past L-1. */
    for (uint32_t a : kRvbAllpass) { const uint32_t l = vm32(ea + a + 4); if (l > 1) vm32_put(ea + a, (vm32(ea + a) + n - 1) % (l - 1) + 1); }
}


/* I3DL2 reverb, the full call (audible input). Reverse-engineered from the
 * plugin and checked bit-exact against captured calls: per channel c (the
 * planar buffer runs as one mono stream, block c continuing from block c-1,
 * state committed after channel 0 only, as the plugin does):
 *  1. the input block goes into ring1 at pos1 + D (header word 3); the block
 *     at pos1 (D samples old) is read back and run through two biquads
 *     (header words 32.. and 44..: b0 b1 b2 a0 a1 a2 x1 x2 y1 y2);
 *  2. that goes into ring2 at pos2; eight taps behind it (delays at words
 *     8..15, gains 16..23) are summed and run through a first-order allpass
 *     (words 24..29) -> x; the output starts as x * word 0;
 *  3. an 8-line FDN (header at +0x13CE0: positions, lengths, input weights,
 *     a one-pole lowpass with an extra previous-output term, and a gain per
 *     line; lines at +0x13E00, 2048-float slots) is fed 0.05 x; its late sum
 *     is stored at +0x26400 and run through four "allpasses"
 *     (w = x + k w[-D], y = w[-D] - k x; +0x23E00..) and mixed into the
 *     output with gain word 1.
 * Arithmetic is the SPU's: single precision, fused multiply-add, rounded
 * toward zero, denormals flushed. A nonzero header word 6 (a rotation that
 * also enables a cross-instance coupling path) is left to the plugin. */
namespace rv {
inline uint32_t u(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
inline void setu(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
inline float f(const uint8_t* p) { const uint32_t v = u(p); float x; memcpy(&x, &v, 4); return x; }
inline void setf(uint8_t* p, float x) { uint32_t v; memcpy(&v, &x, 4); setu(p, v); }
inline uint32_t bits(float x) { uint32_t v; memcpy(&v, &x, 4); return v; }

constexpr uint32_t L1 = 14912, L2 = 5312, R2 = 0xE0, R1 = 0x53E0, FH = 0x13CE0, LN = 0x13E00, AP = 0x23E00, LATE = 0x26400;
constexpr uint32_t kApSec[4] = { 0, 0x980, 0x1300, 0x1C80 };

/* inst: the 0x27400-byte instance (big-endian); in: count raw input words;
 * out: count floats. Returns false (nothing touched) when not supported. */
bool process(uint8_t* inst, const uint32_t* in, float* out, uint32_t count)
{
    const uint32_t nch = count > 1023 ? 2 : 1, n = count > 1023 ? 512 : count;
    uint32_t H[56];
    for (int i = 0; i < 56; i++) H[i] = u(inst + 4 * i);
    auto Hf = [&](int i) { float x; memcpy(&x, &H[i], 4); return x; };
    auto Hset = [&](int i, float x) { memcpy(&H[i], &x, 4); };
    if (Hf(6) != 0.0f) return false;
    const int32_t pos1 = (int32_t)H[2], D = (int32_t)H[3], pos2 = (int32_t)H[4];
    if (pos1 < 0 || pos2 < 0 || D < 0 || n > 512) return false;
    int32_t taps[8]; for (int k = 0; k < 8; k++) taps[k] = (int32_t)H[8 + k];
    static thread_local std::vector<float> lines;   /* 8 x 512 */
    lines.resize(8 * 512);
    float r[512], x[512], late[512], y[512];
    uint8_t ap[9728];
    for (uint32_t c = 0; c < nch; c++) {
        const uint32_t p1 = (uint32_t)(pos1 + (int32_t)(c * n)) % L1, p2 = (uint32_t)(pos2 + (int32_t)(c * n)) % L2;
        for (uint32_t i = 0; i < n; i++) setu(inst + R1 + 4 * ((p1 + (uint32_t)D + i) % L1), in[c * n + i]);
        for (uint32_t i = 0; i < n; i++) r[i] = f(inst + R1 + 4 * ((p1 + i) % L1));
        for (int base : { 32, 44 }) {
            const float b0 = Hf(base), b1 = Hf(base + 1), b2 = Hf(base + 2), a1 = Hf(base + 4), a2 = Hf(base + 5);
            float x1 = Hf(base + 6), x2 = Hf(base + 7), y1 = Hf(base + 8), y2 = Hf(base + 9);
            for (uint32_t i = 0; i < n; i++) {
                const float v = r[i];
                const float t = fma(x2, b2, fma(x1, b1, mul(v, b0)));
                const float o = fma(a2, y2, fma(a1, y1, t));
                x2 = x1; x1 = v; y2 = y1; y1 = o; r[i] = o;
            }
            Hset(base + 6, x1); Hset(base + 7, x2); Hset(base + 8, y1); Hset(base + 9, y2);
        }
        for (uint32_t i = 0; i < n; i++) setf(inst + R2 + 4 * ((p2 + i) % L2), r[i]);
        float g[8]; for (int k = 0; k < 8; k++) g[k] = Hf(16 + k);
        const float c0 = Hf(24), c1 = Hf(25), cf = Hf(27), h0 = Hf(0);
        float xp = Hf(28), yp = Hf(29);
        for (uint32_t i = 0; i < n; i++) {
            float t[8];
            for (int k = 0; k < 8; k++) t[k] = f(inst + R2 + 4 * ((p2 + i + L2 * 2 - (uint32_t)taps[k]) % L2));
            const float er = add(add(fma(t[0], g[0], mul(t[1], g[1])), fma(t[2], g[2], mul(t[3], g[3]))),
                                 add(fma(t[4], g[4], mul(t[5], g[5])), fma(t[6], g[6], mul(t[7], g[7]))));
            const float o = fma(yp, cf, fma(xp, c1, mul(er, c0)));
            xp = er; yp = o; x[i] = o; out[c * n + i] = mul(o, h0);
        }
        Hset(28, xp); Hset(29, yp);
        /* FDN (its header re-read per channel, as the plugin re-fetches it) */
        uint32_t pos[8], ln[8]; float w[8], lp[8], b[8], a[8], gk[8], op[8], e[8];
        for (int k = 0; k < 8; k++) {
            const uint8_t* h = inst + FH;
            pos[k] = u(h + 0x20 + 4 * k); ln[k] = u(h + 0x40 + 4 * k);
            w[k] = f(h + 4 * k); lp[k] = f(h + 0x60 + 4 * k); b[k] = f(h + 0x80 + 4 * k); a[k] = f(h + 0xA0 + 4 * k);
            gk[k] = f(h + 0xC0 + 4 * k); op[k] = f(h + 0xE0 + 4 * k); e[k] = f(h + 0x100 + 4 * k);
            if (ln[k] == 0 || ln[k] > 2048) return c != 0 ? (void)0, false : false;
        }
        for (int k = 0; k < 8; k++)
            for (uint32_t i = 0; i < n; i++) lines[512 * k + i] = f(inst + LN + 8192 * k + 4 * ((pos[k] + i) % ln[k]));
        const float gin = f32bits(0x3D4CCCCCu);
        for (uint32_t t = 0; t < n; t++) {
            float o[8]; for (int k = 0; k < 8; k++) o[k] = lines[512 * k + t];
            late[t] = add(add(add(o[0], o[1]), add(o[2], o[3])), add(add(o[4], o[5]), add(o[6], o[7])));
            const float gx = mul(gin, x[t]);
            for (int k = 0; k < 8; k++) {
                lp[k] = fma(op[k], e[k], fma(o[k], a[k], mul(lp[k], b[k])));
                lines[512 * k + t] = fma(lp[k], gk[k], mul(gx, w[k]));
                op[k] = o[k];
            }
        }
        if (c == 0) {
            for (int k = 0; k < 8; k++) {
                for (uint32_t i = 0; i < n; i++) setf(inst + LN + 8192 * k + 4 * ((pos[k] + i) % ln[k]), lines[512 * k + i]);
                setu(inst + FH + 0x20 + 4 * k, (pos[k] + n) % ln[k]);
                setf(inst + FH + 0x60 + 4 * k, lp[k]); setf(inst + FH + 0xE0 + 4 * k, op[k]);
            }
        }
        for (uint32_t i = 0; i < n; i++) setf(inst + LATE + 4 * (c * n + i), late[i]);
        /* the allpass chain (re-read per channel; committed after channel 0) */
        memcpy(ap, inst + AP, sizeof ap);
        memcpy(y, late, sizeof(float) * n);
        for (uint32_t so : kApSec) {
            uint32_t p = u(ap + so); const uint32_t L = u(ap + so + 4); const float k = f(ap + so + 8);
            if (L < 2 || so + 16 + 4 * (L - 1) > sizeof ap) return false;
            const uint32_t nb = L - 1;
            if (p < 1 || p > nb) return false;
            for (uint32_t i = 0; i < n; i++) {
                uint8_t* cell = ap + so + 16 + 4 * (p - 1);
                const float bq = f(cell), v = y[i];
                setf(cell, fma(bq, k, v));
                y[i] = fnms(v, k, bq);
                p = p % nb + 1;
            }
            setu(ap + so, p);
        }
        const float G = Hf(1);
        for (uint32_t i = 0; i < n; i++) out[c * n + i] = fma(y[i], G, out[c * n + i]);
        if (c == 0) {
            memcpy(inst + AP, ap, sizeof ap);
            H[2] = (uint32_t)(pos1 + (int32_t)n) % L1; H[4] = (uint32_t)(pos2 + (int32_t)n) % L2;
            for (int i = 0; i < 56; i++) setu(inst + 4 * i, H[i]);
        }
    }
    return true;
}
}  // namespace rv

struct RvbPending { int active = 0; uint32_t ea = 0, out = 0, count = 0; std::vector<uint8_t> want; std::vector<float> want_out; };
thread_local RvbPending t_rvb;
struct RvbStat { unsigned long long calls = 0, silent = 0, ok = 0, bad = 0, full = 0, declined = 0; } g_rvb;
std::map<uint32_t, uint32_t> g_rvb_quiet;   /* instance ea -> fast calls since the last full check */

void rvb_report()
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    fprintf(stderr, "[msdsp] reverb: %llu calls, %llu silent, %llu audible native, %llu left to the plugin%s", g_rvb.calls, g_rvb.silent, g_rvb.full, g_rvb.declined, g_mode == 1 ? "" : "\n");
    if (g_mode == 1) fprintf(stderr, " (shadow: %llu match, %llu differ)" "\n", g_rvb.ok, g_rvb.bad);
}

void rvb_shadow_check(const spu_context* c)
{
    if (!t_rvb.active) return;
    t_rvb.active = 0;
    bool same = memcmp(vm_base + t_rvb.ea, t_rvb.want.data(), kI3dl2Inst) == 0;
    if (t_rvb.want_out.empty()) { for (uint32_t i = 0; same && i < t_rvb.count; i++) if (ls32(c, t_rvb.out + 4 * i) & 0x7FFFFFFFu) same = false; }
    else for (uint32_t i = 0; same && i < t_rvb.count; i++) if (ls32(c, t_rvb.out + 4 * i) != rv::bits(t_rvb.want_out[i])) same = false;
    std::lock_guard<std::mutex> lock(g_stat_mu);
    if (same) g_rvb.ok++;
    else if (g_rvb.bad++ < 12) {
        for (uint32_t o = 0; o < kI3dl2Inst; o += 4)
            if (memcmp(vm_base + t_rvb.ea + o, t_rvb.want.data() + o, 4)) {
                uint32_t w; memcpy(&w, t_rvb.want.data() + o, 4);
                fprintf(stderr, "[msdsp] reverb fast path differs at +0x%X: plugin %u, predicted %u" "\n", o, vm32(t_rvb.ea + o),
                        (w >> 24) | (w >> 8 & 0xFF00u) | (w << 8 & 0xFF0000u) | (w << 24));
            }
    }
}

/* Returns 1 when the call was done here. */
int rvb_hook(spu_context* ctx)
{
    const uint32_t pc = ctx->pc;
    if (pc < kSlot + kI3dl2Process) return 0;
    const uint32_t base = pc - kI3dl2Process;
    for (int k = 0; k < 4; k++) if (ls32(ctx, base + 4u * (uint32_t)k) != kI3dl2Hdr[k]) return 0;
    const uint32_t in = ctx->gpr[3]._u32[0] & (SPU_LS_SIZE - 1), out = ctx->gpr[4]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t params = ctx->gpr[5]._u32[0] & (SPU_LS_SIZE - 1), mctx = ctx->gpr[7]._u32[0] & (SPU_LS_SIZE - 1);
    int32_t idx = (int32_t)ls32(ctx, mctx); if (idx == -1) idx = 0;
    const uint32_t ea = ls32(ctx, params) + kI3dl2Inst * (uint32_t)idx;
    uint32_t n, nch; shape(ctx, mctx, &n, &nch);
    const uint32_t count = n * nch;
    bool silent = true;
    for (uint32_t i = 0; silent && i < count; i++) if (ls32(ctx, in + 4 * i) & 0x7FFFFFFFu) silent = false;
    {
        std::lock_guard<std::mutex> lock(g_stat_mu);
        g_rvb.calls++;
        if (!silent) { g_rvb_quiet.erase(ea); rvb_report(); goto audible; }
        auto it = g_rvb_quiet.find(ea);
        const bool trusted = g_mode == 2 && it != g_rvb_quiet.end() && it->second < 64;
        if (!trusted) {
            if (!rvb_memory_silent(ea)) { g_rvb_quiet.erase(ea); rvb_report(); goto audible; }
            g_rvb_quiet[ea] = 0;
        } else it->second++;
        g_rvb.silent++;
        rvb_report();
    }
    if (g_mode == 1) {
        /* Predict, let the plugin run, compare at the next call. */
        t_rvb.want.assign(vm_base + ea, vm_base + ea + kI3dl2Inst);
        std::vector<uint8_t> save = t_rvb.want;
        rvb_advance(ea, n);
        t_rvb.want.assign(vm_base + ea, vm_base + ea + kI3dl2Inst);
        memcpy(vm_base + ea, save.data(), kI3dl2Inst);
        t_rvb.active = 1; t_rvb.ea = ea; t_rvb.out = out; t_rvb.count = count; t_rvb.want_out.clear();
        return 0;
    }
    rvb_advance(ea, n);
    goto done;
audible:
    {
        static thread_local std::vector<uint32_t> inw; static thread_local std::vector<float> o;
        inw.resize(count); o.resize(count);
        for (uint32_t i = 0; i < count; i++) inw[i] = ls32(ctx, in + 4 * i);
        if (g_mode == 1) {
            t_rvb.want.assign(vm_base + ea, vm_base + ea + kI3dl2Inst);
            const bool ok = rv::process(t_rvb.want.data(), inw.data(), o.data(), count);
            std::lock_guard<std::mutex> lock(g_stat_mu);
            if (!ok) { g_rvb.declined++; return 0; }
            g_rvb.full++;
            t_rvb.want_out = o; t_rvb.active = 1; t_rvb.ea = ea; t_rvb.out = out; t_rvb.count = count;
            return 0;
        }
        if (!rv::process(vm_base + ea, inw.data(), o.data(), count)) { std::lock_guard<std::mutex> lock(g_stat_mu); g_rvb.declined++; return 0; }
        { std::lock_guard<std::mutex> lock(g_stat_mu); g_rvb.full++; }
        for (uint32_t i = 0; i < count; i++) lsf_put(ctx, out + 4 * i, o[i]);
        for (int k = 0; k < 4; k++) ctx->gpr[3]._u32[k] = 0;
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        return 1;
    }
done:
    for (uint32_t i = 0; i < count; i++) lsf_put(ctx, out + 4 * i, 0.0f);
    for (int k = 0; k < 4; k++) ctx->gpr[3]._u32[k] = 0;
    ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    return 1;
}


/* Aux send (mstream_dsp_aux_send): the output is a copy of the input, and
 * each of the context's sends with a nonzero level accumulates input x level
 * into a 4 KB slot buffer in main memory. params[0] -> cfg {n0, n1, table};
 * for idx < n0, send k is the 12-byte table entry idx*n1 + k {descriptor,
 * slot, level}; the descriptor (128 bytes) holds the bus header address in
 * word 2 and the slot buffers from word 5. The plugin checks the bus header
 * (word at +2620 zero, flag byte at +2612 + descriptor word 4 zero) and
 * otherwise prints and skips; a call that would take such a path, or the
 * no-bus path, is left to the plugin whole. */
/* The SPU's single-precision a*b + c (fused, toward zero; see rv::). */
inline float fma_rz(float a, float b, float c) { return rv::fma(a, b, c); }

constexpr uint32_t kAuxSendHdr[4] = { 0x43643C02u, 0x42D48882u, 0x4344C902u, 0x4362A582u };
struct AuxSend { uint32_t slot_ea; float level; };
struct AuxPending { int active = 0; uint32_t out = 0, count = 0; std::vector<std::pair<uint32_t, std::vector<uint8_t>>> want; };
thread_local AuxPending t_aux;
struct { unsigned long long calls = 0, native = 0, declined = 0, ok = 0, bad = 0; } g_aux;

void aux_shadow_check(const spu_context* c)
{
    if (!t_aux.active) return;
    t_aux.active = 0;
    bool same = true;
    for (auto& w : t_aux.want) if (memcmp(vm_base + w.first, w.second.data(), w.second.size())) same = false;
    std::lock_guard<std::mutex> lock(g_stat_mu);
    if (same) g_aux.ok++;
    else if (g_aux.bad++ < 6)
        for (auto& w : t_aux.want)
            for (uint32_t o = 0; o < w.second.size(); o += 4)
                if (memcmp(vm_base + w.first + o, w.second.data() + o, 4)) {
                    uint32_t u; memcpy(&u, w.second.data() + o, 4);
                    const uint32_t be = (u >> 24) | (u >> 8 & 0xFF00u) | (u << 8 & 0xFF0000u) | (u << 24);
                    fprintf(stderr, "[msdsp] aux send differs at 0x%X+0x%X: plugin %.8g predicted %.8g" "\n", w.first, o, vmf(w.first + o), f32bits(be));
                    break;
                }
}

int aux_hook(spu_context* ctx)
{
    const uint32_t pc = ctx->pc;
    if (pc < kSlot + 0x70) return 0;
    const uint32_t base = pc - 0x70;
    for (int k = 0; k < 4; k++) if (ls32(ctx, base + 4u * (uint32_t)k) != kAuxSendHdr[k]) return 0;
    const uint32_t in = ctx->gpr[3]._u32[0] & (SPU_LS_SIZE - 1), out = ctx->gpr[4]._u32[0] & (SPU_LS_SIZE - 1);
    const uint32_t params = ctx->gpr[5]._u32[0] & (SPU_LS_SIZE - 1), mctx = ctx->gpr[7]._u32[0] & (SPU_LS_SIZE - 1);
    int32_t idx = (int32_t)ls32(ctx, mctx); if (idx == -1) idx = 0;
    const uint32_t count = (ls32(ctx, mctx + 44) + 63) & ~63u;   /* the plugin copies whole 64-float steps */
    const uint32_t cfg = ls32(ctx, params);
    const int32_t n0 = (int32_t)vm32(cfg), n1 = (int32_t)vm32(cfg + 4);
    const uint32_t table = vm32(cfg + 8);
    AuxSend sends[16]; int ns = 0;
    if (idx < n0 && n1 > 0) {
        if (n1 > 16) { std::lock_guard<std::mutex> l(g_stat_mu); g_aux.calls++; g_aux.declined++; return 0; }
        for (int32_t k = 0; k < n1; k++) {
            const uint32_t e = table + 12u * (uint32_t)(idx * n1 + k);
            const uint32_t desc = vm32(e);
            if (!desc) continue;
            const float level = vmf(e + 8);
            if (level == 0.0f) continue;
            const uint32_t bus = vm32(desc + 8);
            bool ok = bus != 0 && vm32(bus + 2620) == 0 && vm_base[bus + 2612 + vm32(desc + 16)] == 0;
            if (!ok) { std::lock_guard<std::mutex> l(g_stat_mu); g_aux.calls++; g_aux.declined++; return 0; }
            sends[ns++] = { vm32(desc + 20 + 4 * vm32(e + 4)), level };
        }
    }
    {
        std::lock_guard<std::mutex> l(g_stat_mu);
        g_aux.calls++; g_aux.native++;
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= std::chrono::seconds(10)) {
            last = now;
            fprintf(stderr, "[msdsp] aux send: %llu calls, %llu native, %llu left to the plugin", g_aux.calls, g_aux.native, g_aux.declined);
            if (g_mode == 1) fprintf(stderr, " (shadow: %llu match, %llu differ)", g_aux.ok, g_aux.bad);
            fprintf(stderr, "\n");
        }
    }
    const uint32_t mix = ls32(ctx, mctx + 44);   /* the mix loop covers count/4 quads in 16-quad steps */
    const uint32_t mixn = ((mix >> 2) + 15) / 16 * 64;
    if (g_mode == 1) {
        t_aux.want.clear();
        for (int k = 0; k < ns; k++) {
            std::vector<uint8_t> b(vm_base + sends[k].slot_ea, vm_base + sends[k].slot_ea + 4 * mixn);
            /* sends to one slot accumulate in order */
            for (auto& w : t_aux.want) if (w.first == sends[k].slot_ea) { b = w.second; break; }
            for (uint32_t i = 0; i < mixn; i++) {
                uint32_t u; memcpy(&u, &b[4 * i], 4);
                const float acc = f32bits((u >> 24) | (u >> 8 & 0xFF00u) | (u << 8 & 0xFF0000u) | (u << 24));
                const float y = fma_rz(lsf(ctx, in + 4 * i), sends[k].level, acc);
                uint32_t v; memcpy(&v, &y, 4);
                v = (v >> 24) | (v >> 8 & 0xFF00u) | (v << 8 & 0xFF0000u) | (v << 24);
                memcpy(&b[4 * i], &v, 4);
            }
            bool merged = false;
            for (auto& w : t_aux.want) if (w.first == sends[k].slot_ea) { w.second = b; merged = true; }
            if (!merged) t_aux.want.emplace_back(sends[k].slot_ea, std::move(b));
        }
        t_aux.active = 1; t_aux.out = out; t_aux.count = count;
        return 0;
    }
    for (int k = 0; k < ns; k++)
        for (uint32_t i = 0; i < mixn; i++) {
            const uint32_t a = sends[k].slot_ea + 4 * i;
            vmf_put(a, fma_rz(lsf(ctx, in + 4 * i), sends[k].level, vmf(a)));
        }
    if (in != out) for (uint32_t i = 0; i < count; i++) lsf_put(ctx, out + 4 * i, lsf(ctx, in + 4 * i));
    for (int k = 0; k < 4; k++) ctx->gpr[3]._u32[k] = 0;
    ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    return 1;
}


/* HDFURY_MSDSP_PROF=1: wall time from each call into the plugin slot to the
 * mixer's next hooked branch, by (window id = the word at LS 0x37000, pc):
 * where the mixer's interpreted plugin time goes. */
struct ProfKey { uint32_t win, pc; bool operator<(const ProfKey& o) const { return win != o.win ? win < o.win : pc < o.pc; } };
std::map<ProfKey, std::pair<double, unsigned long long>> g_prof;
ProfKey t_prof_key; std::chrono::steady_clock::time_point t_prof_t0; bool t_prof_open = false;
void prof_hook(const spu_context* c)
{
    static int on = -1; if (on < 0) on = getenv("HDFURY_MSDSP_PROF") ? 1 : 0;
    if (!on) return;
    const auto now = std::chrono::steady_clock::now();
    if (t_prof_open) {
        auto& e = g_prof[t_prof_key];
        e.first += std::chrono::duration<double>(now - t_prof_t0).count(); e.second++;
        t_prof_open = false;
    }
    if (c->pc >= kSlot && c->pc < kSlotEnd) { t_prof_key = { ls32(c, kSlot), c->pc }; t_prof_t0 = now; t_prof_open = true; }
    static auto last = now;
    if (now - last >= std::chrono::seconds(10)) {
        const double span = std::chrono::duration<double>(now - last).count();
        last = now;
        std::vector<std::pair<double, ProfKey>> v;
        for (auto& kv : g_prof) v.push_back({ kv.second.first, kv.first });
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        fprintf(stderr, "[msdsp] prof:");
        for (size_t i = 0; i < v.size() && i < 8; i++)
            fprintf(stderr, " win %08X pc 0x%05X %.1f%% (%llu)", v[i].second.win, v[i].second.pc, 100.0 * v[i].first / span, g_prof[v[i].second].second);
        fprintf(stderr, "\n");
        g_prof.clear();
    }
}

}  // namespace
extern "C" int hdfury_jm_hook(spu_context* ctx);   /* jm_native.cpp */
namespace {

/* Flush-to-zero and denormals-are-zero while a native effect runs, unless
 * the arithmetic is exact (it handles SPU zeros itself); the thread's own
 * mode is restored after, for the recompiled SPU code around it. */
#if defined(__aarch64__)
/* FPCR.FZ (bit 24) flushes denormal inputs and outputs alike: FTZ and DAZ. */
inline uint64_t fpcr_get() { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
inline void fpcr_set(uint64_t v) { __asm__ volatile("msr fpcr, %0" : : "r"(v)); }
struct FtzScope {
    uint64_t saved = 0; bool set = false;
    FtzScope() { if (!g_exact) { saved = fpcr_get(); fpcr_set(saved | (1ull << 24)); set = true; } }
    ~FtzScope() { if (set) fpcr_set(saved); }
};
#else
struct FtzScope {
    unsigned saved = 0; bool set = false;
    FtzScope() { if (!g_exact) { saved = _mm_getcsr(); _mm_setcsr(saved | _MM_FLUSH_ZERO_ON | _MM_DENORMALS_ZERO_ON); set = true; } }
    ~FtzScope() { if (set) _mm_setcsr(saved); }
};
#endif

/* The mixer's thread ahead of the game's others: it has 10-20 ms to spare, and
 * needs most of a core for a race. On Windows main.cpp finds it by its name,
 * which other hosts do not give it; here it raises itself. (Android lets an
 * app do so; a Linux desktop usually does not, and it stays as it was.) */
void raise_mixer()
{
#ifndef _WIN32
    static thread_local bool done = false;
    if (done) return;
    done = true;
    const char* e = getenv("HDFURY_AUDIO_PRIO");
    if (e && *e == '0') return;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    /* and the game's thread that starts each of its rounds (names stop at 15 letters here) */
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* t = readdir(d)) {
            const std::string path = std::string("/proc/self/task/") + t->d_name + "/comm";
            char name[32] = "";
            if (FILE* f = fopen(path.c_str(), "r")) { if (!fgets(name, sizeof name, f)) name[0] = 0; fclose(f); }
            if (!strncmp(name, "ppu Audio MS Up", 15)) setpriority(PRIO_PROCESS, (id_t)atoi(t->d_name), -10);
        }
        closedir(d);
    }
#endif
}

/* The switches, at the mixer's first call: not as the program loads, when
 * Android's env.txt has not been read yet (main() does that). */
bool read_switches()
{
    const char* m = getenv("HDFURY_MSDSP");
    /* Native unless told otherwise: interpreted, the mixer misses its
     * deadline and the sound breaks up even in the menus.
     * HDFURY_MSDSP=0 (or plugin) runs the plugins; shadow compares. */
    g_mode = !m || !*m || !strcmp(m, "native") ? 2 : !strcmp(m, "shadow") ? 1 : 0;
    g_commit_state = g_mode == 2;
    { const char* x = getenv("HDFURY_MSDSP_EXACT"); g_exact = g_mode == 1 || (x && *x == '1'); }
    const char* e = getenv("HDFURY_MSDSP_TRACE");
    if (e && *e) {
        snprintf(g_prefix, sizeof g_prefix, "%s", e);
        fprintf(stderr, "[msdsp] tracing plugin calls -> %s_*\n", g_prefix);
    }
    g_last = g_stat_last = std::chrono::steady_clock::now();
    if (g_mode) fprintf(stderr, "[msdsp] native effects: %s%s\n", g_mode == 1 ? "shadow (compare only)" : "on",
                        g_exact ? ", SPU-exact arithmetic" : "");
    return true;
}

int native_hook(spu_context* ctx)
{
    static const bool read = read_switches();
    (void)read;
    if ((int)ctx->image_id == 360460871) return hdfury_jm_hook(ctx);   /* the Wws job manager */
    if (g_prefix[0]) trace_hook(ctx);
    const uint32_t pc = ctx->pc;
    if ((int)ctx->image_id != kMixerImage) return 0;
    raise_mixer();
    prof_hook(ctx);
    if (g_mode == 1) shadow_check(ctx);
    capture_after(ctx);
    if (pc >= kSlot && pc < kSlotEnd) capture_before(ctx);
    if (g_mode == 1) rvb_shadow_check(ctx);
    if (g_mode == 1) aux_shadow_check(ctx);
    {   /* HDFURY_MSDSP_LSDUMP=<file>,<pc hex>: save the local store once, at a call to pc */
        static const char* d = getenv("HDFURY_MSDSP_LSDUMP");
        static uint32_t at = d && strchr(d, ',') ? (uint32_t)strtoul(strchr(d, ',') + 1, nullptr, 16) : 0;
        if (at && pc == at) {
            std::string f(d, strchr(d, ',') - d);
            if (FILE* o = fopen(f.c_str(), "wb")) { fwrite(ctx->ls, 1, SPU_LS_SIZE, o); fclose(o); }
            at = 0;
        }
    }
    if (pc < kSlot || pc >= kSlotEnd) return 0;
    static const char* only = getenv("HDFURY_MSDSP_ONLY");   /* comma list of plugin names */
    if (g_mode == 2 && !only && entry_hook(ctx)) return 1;
    FtzScope ftz;
    if (g_mode && (!only || strstr(only, "reverb")) && rvb_hook(ctx)) return 1;
    if (g_mode && (!only || strstr(only, "aux_send")) && aux_hook(ctx)) return 1;
    for (const Plugin& p : kPlugins) {
        if (pc < kSlot + p.process) continue;
        if (only && !strstr(only, p.name)) continue;
        const uint32_t base = pc - p.process;
        if (ls32(ctx, base) != p.hdr[0] || ls32(ctx, base + 4) != p.hdr[1] ||
            ls32(ctx, base + 8) != p.hdr[2] || ls32(ctx, base + 12) != p.hdr[3]) continue;
        const uint32_t in = ctx->gpr[3]._u32[0] & (SPU_LS_SIZE - 1), out = ctx->gpr[4]._u32[0] & (SPU_LS_SIZE - 1);
        const uint32_t params = ctx->gpr[5]._u32[0] & (SPU_LS_SIZE - 1), mctx = ctx->gpr[7]._u32[0] & (SPU_LS_SIZE - 1);
        static thread_local std::vector<float> buf;
        buf.resize(8192);
        uint32_t n = 0;
        p.fn(ctx, in, params, mctx, buf.data(), &n);
        if (n == ~0u) { std::lock_guard<std::mutex> lock(g_stat_mu); g_declined[p.name]++; return 0; }   /* not this kind of call */
        if (g_mode == 1) {
            t_pending.active = 1; t_pending.p = &p; t_pending.out = out; t_pending.n = n;
            t_pending.chk_ea = t_chk_ea; t_pending.chk_val = t_chk_val; t_chk_ea = 0;
            t_pending.want.assign(buf.begin(), buf.begin() + n);
            t_pending.dump_in.clear(); t_pending.dump_blk.clear();
            if (getenv("HDFURY_MSDSP_DUMP") || getenv("HDFURY_MSDSP_LEVELDUMP")) {
                for (uint32_t i = 0; i < n; i++) t_pending.dump_in.push_back(lsf(ctx, in + 4 * i));
                const uint32_t blk = ls32(ctx, params);
                if (blk && blk < 0xF0000000u) t_pending.dump_blk.assign(vm_base + blk, vm_base + blk + 384);
            }
            return 0;                       /* the plugin runs; compared at the next call */
        }
        {   /* HDFURY_MSDSP_LOG=1: the first native calls of each plugin */
            static int log = -1; if (log < 0) log = getenv("HDFURY_MSDSP_LOG") ? 1 : 0;
            static std::map<const Plugin*, int> seen;
            if (log && seen[&p]++ < 12)
                fprintf(stderr, "[msdsp] native %s: lr 0x%X in 0x%X out 0x%X params 0x%X ctx 0x%X idx %d count %u p0 0x%X p1 0x%X p2 0x%X wrote %u\n",
                        p.name, ctx->gpr[0]._u32[0], in, out, params, mctx, (int)ls32(ctx, mctx), ls32(ctx, mctx + 44),
                        ls32(ctx, params), ls32(ctx, params + 4), ls32(ctx, params + 8), n);
        }
        for (uint32_t i = 0; i < n; i++) lsf_put(ctx, out + 4 * i, buf[i]);
        for (int k = 0; k < 4; k++) ctx->gpr[3]._u32[k] = 0;   /* the plugin returns 0 */
        /* ...to its caller: leave pc at the return address, as the plugin's
         * own bi $r0 would. Left at the plugin, a caller that re-dispatches
         * on pc runs the call a second time (with r3 = 0 as its input). */
        ctx->pc = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        return 1;
    }
    return 0;
}

struct Init {
    Init() { g_spu_branch_hook = native_hook; }   /* also the job manager shortcuts (jm_native.cpp) */
} g_init;
}  // namespace
