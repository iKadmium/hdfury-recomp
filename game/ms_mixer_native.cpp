// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * MultiStream's mixer, natively: its hot inner routines.
 *
 * In a race the mixer SPU task (one host thread) spends most of each 10 ms
 * round in a handful of textbook signal-processing routines (docs/PLAN.md,
 * "Audio glitches at slowdowns"). Each one here is written from the algorithm
 * or the public format, not translated from the lifted code, and reached
 * through an SPU entry hook (game/CMakeLists.txt, HDFURY_SPU_HOOKS): the hook
 * runs first thing in the lifted function and, when it returns 1, the lifted
 * body never runs.
 *
 * The originals use SPU single precision (truncating fma); these use host
 * floats, so results differ in the last bits. The bar is audible: shadow mode
 * checks every call against the lifted routine and reports the worst relative
 * RMS difference per routine.
 *
 *   HDFURY_MSMIX=native   (default) the native routines do the work
 *   HDFURY_MSMIX=shadow   run both, keep the original's output, compare
 *   HDFURY_MSMIX=0        the lifted routines only
 *   HDFURY_MSMIX_OFF=a,b  leave these routines lifted (vag, cubic, fill, fft,
 *                         rfft, mix): for A/B measurements of one routine
 *
 * Routines:
 *   0x30D8  PS-ADPCM ("VAG") frame decode
 *   0xBFAC  Catmull-Rom resampler loop (of the routine at 0xBE90)
 *   0x8E2C, 0x8ED8  buffer fills (exact; native in native mode only)
 *   0x5560  the output stage's 1024-point FFT (8 a round, one per channel)
 *   0x5B90  the same FFT on a real input (the forward side of the mix)
 *   0xF728, 0x10578, 0x11FE0, 0x122D0  a voice added into an output channel
 *
 * Most of a round is silence: no sound on most voices, and nothing in six of
 * the eight channels. A silent FFT and a gain of zero are recognised and not
 * worked out.
 */
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "spu_context.h"

#define MIXER_FN(addr) spu_e33837bb55e56b6d6ae06bac574b8fa614976a6c4cf40b0b98348c868d490c53_spu_func_##addr
extern "C" void MIXER_FN(000030D8)(spu_context*);

namespace {

int g_mode = 2;   /* 0 off, 1 shadow, 2 native */
thread_local bool t_inner;   /* shadow: the lifted body is running under our hook */

inline uint8_t* ls(spu_context* c, uint32_t a) { return c->ls + (a & SPU_LS_MASK); }

inline float ls_get_f32(const uint8_t* p)
{
    const uint32_t u = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    float f; memcpy(&f, &u, 4); return f;
}

inline void ls_put_f32(uint8_t* p, float f)
{
    uint32_t u; memcpy(&u, &f, 4);
    p[0] = (uint8_t)(u >> 24); p[1] = (uint8_t)(u >> 16); p[2] = (uint8_t)(u >> 8); p[3] = (uint8_t)u;
}

/* Byte b (0 = first in local store) of a register. */
inline uint8_t reg_byte(const u128& r, int b) { return (uint8_t)(r._u32[b >> 2] >> (24 - 8 * (b & 3))); }

/* ---- shadow statistics ------------------------------------------------------ */
struct Stats {
    const char* name;
    bool off = false;   /* HDFURY_MSMIX_OFF: this routine stays lifted */
    unsigned long long calls = 0, over = 0;
    double worst = 0;   /* relative RMS difference, worst single call */
    double worst_sig = 0, worst_abs = 0;   /* that call's signal RMS, and the worst absolute RMS difference */
};
Stats g_vag{ "vag" }, g_cubic{ "cubic" }, g_fft{ "fft" }, g_rfft{ "rfft" }, g_fill{ "fill" }, g_mix{ "mix" };
Stats* const g_stats[] = { &g_vag, &g_cubic, &g_fft, &g_rfft, &g_fill, &g_mix };
std::chrono::steady_clock::time_point g_last;

/* Relative RMS difference between n floats (big-endian, in local store) and ours. */
double g_sig, g_abs;   /* the last rel_rms call's signal and difference RMS */
double rel_rms(const uint8_t* orig, const float* ours, int n)
{
    double e = 0, s = 0;
    for (int i = 0; i < n; i++) {
        const double o = ls_get_f32(orig + 4 * i), d = o - ours[i];
        e += d * d; s += o * o;
    }
    g_sig = std::sqrt(s / n); g_abs = std::sqrt(e / n);
    return s > 1e-24 ? std::sqrt(e / s) : std::sqrt(e / n) * 1e6;   /* silence: absolute, scaled up */
}

void shadow_note(Stats& st, double r)
{
    st.calls++;
    if (r > 0.05) st.over++;
    if (r > st.worst) { st.worst = r; st.worst_sig = g_sig; }
    if (g_abs > st.worst_abs) st.worst_abs = g_abs;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last >= std::chrono::seconds(10)) {
        g_last = now;
        for (const Stats* s : g_stats)
            if (s->calls) fprintf(stderr, "[msmix] shadow %s: %llu calls, worst relative RMS %.2e (signal RMS %.1e), worst absolute %.1e, %llu over 5%%\n",
                    s->name, s->calls, s->worst, s->worst_sig, s->worst_abs, s->over);
    }
}

/* ---- PS-ADPCM frame decode (0x30D8) -------------------------------------------
 * The PlayStation ADPCM format: a 16-byte frame holds 28 4-bit samples. Byte 0
 * is (filter << 4) | shift, byte 1 flags, bytes 2..15 the samples, low nibble
 * first. Each sample is the nibble, sign-extended, scaled by 2^(12 - shift),
 * plus a two-tap prediction from the previous two outputs:
 *     s[n] = x[n] + K1 * s[n-1] + K2 * s[n-2]
 * Output is float, 1.0 = full scale (s / 32768).
 *
 * Call: r3 the frame (in the register), r4 the output (28 floats, LS), r5
 * words 2 and 3 the history s[-2], s[-1]. The filter pairs are the mixer's
 * own tables (LS 0x171A0 for K2, 0x171B0 for K1), stored as the top two bytes
 * of each float: byte f and byte f|8. Nothing is returned in registers. */
constexpr uint32_t kVagK2 = 0x171A0, kVagK1 = 0x171B0;

float vag_coef(spu_context* c, uint32_t table, int f)
{
    const uint8_t* t = ls(c, table);
    const uint32_t u = (uint32_t)t[f] << 24 | (uint32_t)t[f | 8] << 16;
    float k; memcpy(&k, &u, 4); return k;
}

void vag_decode(spu_context* c, float out[28])
{
    const u128& frame = c->gpr[3];
    const uint8_t head = reg_byte(frame, 0);
    const int shift = head & 15, filter = head >> 4;
    const float k1 = vag_coef(c, kVagK1, filter), k2 = vag_coef(c, kVagK2, filter);
    float s2, s1;
    { u128 h = c->gpr[5]; memcpy(&s2, &h._u32[2], 4); memcpy(&s1, &h._u32[3], 4); }
    const float unit = 1.0f / 2147483648.0f;   /* nibble in bits 28..31 of an int: 2^-31 */
    for (int n = 0; n < 28; n++) {
        const uint8_t b = reg_byte(frame, 2 + (n >> 1));
        const int32_t nib = (int32_t)((uint32_t)((n & 1) ? b >> 4 : b & 15) << 28);
        const float x = (float)(nib >> shift) * unit;
        const float s = (float)((double)k1 * s1 + ((double)k2 * s2 + x));
        out[n] = s;
        s2 = s1; s1 = s;
    }
}

/* ---- Catmull-Rom resampler loop (0xBFAC, exit 0xC3F8) --------------------------
 * The routine at 0xBE90 resamples 16-bit PCM (big-endian, in local store) to
 * float with a 4-point Catmull-Rom spline: for an output at source position
 * p, i = trunc(p), t = p - i, from samples y0..y3 at i..i+3 (the routine's
 * own positions are offset so y1 is the sample at or before the point),
 *     out = y1 + t(c1 + t(c2 + t c3)),   c1 = (y2 - y0) / 2,
 *     c2 = y0 - 5/2 y1 + 2 y2 - 1/2 y3,  c3 = (3(y1 - y2) + y3 - y0) / 2.
 * Its loop makes 16 outputs a pass from four position vectors (r70, r69, r68,
 * r67: four consecutive outputs each), stepping each by 16 steps a pass (r60
 * holds 4 steps; the vectors leapfrog). We replace the whole loop at its
 * first pass and continue at its exit block, which reads the next pass's
 * positions back from the stack (r1 + 0x20, where the loop keeps them).
 *
 *   r81 source - 16, r66 output, r71 passes done, r72 passes to do
 *
 * The positions step exactly as the lifted loop's do (single precision, the
 * same leapfrog order), so the phase carried from block to block matches.
 * Lifted SPU code does its float maths on host IEEE (HDFURY_SPU_FAST_FLOAT,
 * on by default), rounding to nearest; real hardware rounds toward zero,
 * which over a block drifts the phase by ~1e-5 of a step: inaudible either
 * way, but shadow mode compares against the lifted loop, so we match it. */

inline float s16_at(spu_context* c, uint32_t a)
{
    const uint8_t* p = ls(c, a);
    return (float)(int16_t)(p[0] << 8 | p[1]) * (1.0f / 32768.0f);
}

inline float reg_f32(const u128& r, int k) { float f; memcpy(&f, &r._u32[k], 4); return f; }

/* n passes from positions pos[4][4]: 16 n floats to dst. Leaves pos at the
 * next pass's. */
void cubic_run(spu_context* c, uint32_t src, int n, float pos[4][4], const float step4[4], float* dst)
{
    for (int it = 0; it < n; it++) {
        for (int q = 0; q < 4; q++) {
            for (int l = 0; l < 4; l++) {
                const float p = pos[q][l];
                const int32_t i = (int32_t)p;
                const float t = p - (float)i;
                const uint32_t a = src + 2u * (uint32_t)i;
                const float y0 = s16_at(c, a), y1 = s16_at(c, a + 2), y2 = s16_at(c, a + 4), y3 = s16_at(c, a + 6);
                const float h = 0.5f * (y2 - y0);       /* c1 */
                const float d1 = y1 - y2;
                const float e = h + d1;
                const float c3 = 0.5f * (y3 - y1) + (d1 + e);
                const float nc2 = e + c3;                /* -c2 */
                const float y = t * (t * (t * c3 - nc2) + h) + y1;
                dst[16 * it + 4 * q + l] = y;
            }
        }
        for (int l = 0; l < 4; l++) {
            pos[0][l] = pos[3][l] + step4[l];
            pos[1][l] = pos[0][l] + step4[l];
            pos[2][l] = pos[1][l] + step4[l];
            pos[3][l] = pos[2][l] + step4[l];
        }
    }
}

struct CubicPending { bool on = false; uint32_t out = 0; int n = 0; };
thread_local float t_cubic_buf[64 * 16];
thread_local CubicPending t_cubic;

/* ---- buffer fills (0x8E2C, 0x8ED8) ----------------------------------------------
 * do { store q at r3; r3 += 16 } while (r3 != end). Done natively when the
 * range is a whole number of quads ahead; otherwise left to the loop. */
int fill(spu_context* c, int val_reg, int end_reg, int flag_reg)
{
    const uint32_t a = c->gpr[3]._u32[0], end = c->gpr[end_reg]._u32[0];
    const uint32_t len = end - a;
    if (len == 0 || (len & 15) || len > SPU_LS_SIZE || (a & 15)) return 0;
    uint8_t q[16];
    for (int b = 0; b < 16; b++) q[b] = reg_byte(c->gpr[val_reg], b);
    if ((a & SPU_LS_MASK) + len > SPU_LS_SIZE) return 0;   /* round the end of local store: the loop's */
    uint8_t* const to = ls(c, a);
    bool same = true;
    for (int b = 1; b < 16; b++) same &= q[b] == q[0];
    if (same) memset(to, q[0], len);   /* nearly always a clear, and megabytes of them a round */
    else for (uint32_t off = 0; off < len; off += 16) memcpy(to + off, q, 16);
    for (int k = 0; k < 4; k++) {
        c->gpr[3]._u32[k] += len;
        c->gpr[flag_reg]._u32[k] = c->gpr[3]._u32[k] == c->gpr[end_reg]._u32[k] ? 0xFFFFFFFFu : 0;
    }
    return 1;
}

/* ---- a voice into a channel (0xF728, 0x10578, 0x11FE0, 0x122D0) -------------------
 * Four copies of one loop: y[] += g * x[] over 32 floats a pass, x at r19, y at
 * r18, g in r20 (a lane each), the quads done so far in r21, the end in r22 or
 * r23. Every voice is added into all eight channels, and to a stereo output
 * six of the gains are zero.
 *
 * All passes but the last are done here and the lifted loop does that one, so
 * every register it leaves is its own. */
struct MixPending { uint32_t y = 0; int n = 0; };
thread_local MixPending t_mix;
thread_local float t_mix_buf[SPU_LS_SIZE / 4];

int mix_add(spu_context* c, int end_reg)
{
    if (!g_mode || g_mix.off) return 0;
    const int32_t at = (int32_t)c->gpr[21]._u32[0], end = (int32_t)c->gpr[end_reg]._u32[0];
    if (end - at <= 8 || end - at > SPU_LS_SIZE / 16) return 0;   /* one pass, or no sense */
    const uint32_t passes = (uint32_t)(end - at + 7) / 8 - 1, len = passes * 128;
    const uint32_t xa = c->gpr[19]._u32[0] & SPU_LS_MASK, ya = c->gpr[18]._u32[0] & SPU_LS_MASK;
    if ((xa & 15) || (ya & 15) || xa + len > SPU_LS_SIZE || ya + len > SPU_LS_SIZE) return 0;
    if (xa < ya + len && ya < xa + len) return 0;                 /* overlapping: in order */
    float g[4];
    for (int l = 0; l < 4; l++) g[l] = reg_f32(c->gpr[20], l);
    const uint8_t* x = ls(c, xa);
    uint8_t* y = ls(c, ya);
    if (g_mode == 1) {   /* shadow: the lifted loop does it all; its exit compares */
        for (uint32_t i = 0; i < len / 4; i++) t_mix_buf[i] = ls_get_f32(y + 4 * i) + g[i & 3] * ls_get_f32(x + 4 * i);
        t_mix = { ya, (int)(len / 4) };
        return 0;
    }
    if (g[0] != 0 || g[1] != 0 || g[2] != 0 || g[3] != 0) {
        for (uint32_t off = 0; off < len; off += 128) {
            float a[32], b[32];
            for (int i = 0; i < 32; i++) { a[i] = ls_get_f32(x + off + 4 * i); b[i] = ls_get_f32(y + off + 4 * i); }
            for (int i = 0; i < 32; i++) b[i] += g[i & 3] * a[i];
            for (int i = 0; i < 32; i++) ls_put_f32(y + off + 4 * i, b[i]);
        }
    }
    for (int k = 0; k < 4; k++) {
        c->gpr[18]._u32[k] += len; c->gpr[19]._u32[k] += len; c->gpr[21]._u32[k] += 8 * passes;
    }
    return 0;   /* the last pass */
}

}  // namespace

extern "C" int hdfury_msmix_mix_r22(spu_context* ctx) { return mix_add(ctx, 22); }
extern "C" int hdfury_msmix_mix_r23(spu_context* ctx) { return mix_add(ctx, 23); }
/* Shadow only: at the code after each of the loops; compare. */
extern "C" int hdfury_msmix_mix_done(spu_context* ctx)
{
    if (t_mix.n) { shadow_note(g_mix, rel_rms(ls(ctx, t_mix.y), t_mix_buf, t_mix.n)); t_mix.n = 0; }
    return 0;
}

extern "C" int hdfury_msmix_cubic(spu_context* ctx)
{
    if (!g_mode || g_cubic.off || ctx->gpr[71]._u32[0] != 0) return 0;   /* only at the first pass */
    const int n = (int)ctx->gpr[72]._u32[0];
    if (n <= 0 || n > 64) return 0;
    float pos[4][4], step4[4];
    for (int l = 0; l < 4; l++) {
        pos[0][l] = reg_f32(ctx->gpr[70], l); pos[1][l] = reg_f32(ctx->gpr[69], l);
        pos[2][l] = reg_f32(ctx->gpr[68], l); pos[3][l] = reg_f32(ctx->gpr[67], l);
        step4[l] = reg_f32(ctx->gpr[60], l);
    }
    const uint32_t src = ctx->gpr[81]._u32[0], out = ctx->gpr[66]._u32[0];
    float* const buf = t_cubic_buf;
    cubic_run(ctx, src, n, pos, step4, buf);
    if (g_mode == 1) {
        /* Shadow: the lifted loop runs; its exit hook compares. */
        t_cubic.on = true; t_cubic.out = out; t_cubic.n = n;
        return 0;
    }
    for (int i = 0; i < 16 * n; i++) ls_put_f32(ls(ctx, out + 4u * i), buf[i]);
    /* The state the loop leaves: the next pass's positions on the stack and
     * in r70..r67, the pass count reached, the output pointer advanced. */
    const uint32_t sp = ctx->gpr[1]._u32[0];
    for (int l = 0; l < 4; l++) {
        ls_put_f32(ls(ctx, sp + 0x20 + 4u * l), pos[0][l]);
        memcpy(&ctx->gpr[70]._u32[l], &pos[0][l], 4); memcpy(&ctx->gpr[69]._u32[l], &pos[1][l], 4);
        memcpy(&ctx->gpr[68]._u32[l], &pos[2][l], 4); memcpy(&ctx->gpr[67]._u32[l], &pos[3][l], 4);
    }
    ctx->gpr[71]._u32[0] = (uint32_t)n;
    ctx->gpr[66]._u32[0] = out + 64u * (uint32_t)n;
    return 1;
}

/* Shadow only: the loop has finished; compare its output with ours. */
extern "C" int hdfury_msmix_cubic_exit(spu_context* ctx)
{
    CubicPending& pd = t_cubic;
    if (!pd.on) return 0;
    pd.on = false;
    shadow_note(g_cubic, rel_rms(ls(ctx, pd.out), t_cubic_buf, 16 * pd.n));
    return 0;
}

extern "C" int hdfury_msmix_fill_a(spu_context* ctx) { return g_mode == 2 && !g_fill.off && fill(ctx, 6, 4, 14); }
extern "C" int hdfury_msmix_fill_b(spu_context* ctx) { return g_mode == 2 && !g_fill.off && fill(ctx, 80, 94, 48); }

extern "C" int hdfury_msmix_vag(spu_context* ctx)
{
    if (t_inner || !g_mode || g_vag.off) return 0;
    float out[28];
    vag_decode(ctx, out);
    const uint32_t dst = ctx->gpr[4]._u32[0] & SPU_LS_MASK & ~0xFu;
    if (g_mode == 1) {
        t_inner = true;
        MIXER_FN(000030D8)(ctx);   /* leaf: returns here (host_depth > 0) */
        t_inner = false;
        shadow_note(g_vag, rel_rms(ls(ctx, dst), out, 28));
        return 1;   /* the original ran; its output stands */
    }
    uint8_t* p = ls(ctx, dst);
    for (int n = 0; n < 28; n++) ls_put_f32(p + 4 * n, out[n]);
    return 1;
}

namespace {
struct Init {
    Init()
    {
        const char* m = getenv("HDFURY_MSMIX");
        g_mode = !m || !*m || !strcmp(m, "native") ? 2 : !strcmp(m, "shadow") ? 1 : 0;
        g_last = std::chrono::steady_clock::now();
        fprintf(stderr, "[msmix] native mixer routines: %s\n", g_mode == 2 ? "on" : g_mode == 1 ? "shadow (compare only)" : "off");
        if (const char* o = getenv("HDFURY_MSMIX_OFF"))
            for (Stats* s : g_stats) {
                const size_t n = strlen(s->name);
                for (const char* q = o; (q = strstr(q, s->name)); q += n)
                    if ((q == o || q[-1] == ',') && (q[n] == ',' || !q[n])) {
                        s->off = true;
                        fprintf(stderr, "[msmix] %s stays lifted (HDFURY_MSMIX_OFF)\n", s->name);
                        break;
                    }
            }
    }
} g_init;

}  // namespace

/* ---- the output stage's FFT (0x5560) ------------------------------------------
 * The mixer's output stage (0x5678) turns each output channel's half-spectrum
 * into 512 new samples a round: it unpacks the spectrum and mirrors it
 * (conjugate-symmetric) into split real/imaginary arrays, runs a complex FFT
 * with the arrays swapped (0x4D70: an inverse transform done forwards), then
 * overlap-adds the real half and scales by 1/1024. The FFT itself is 0x5560:
 * a 1024-point forward DFT, X[k] = sum_n x[n] e^(-2 pi i k n / 1024), in
 * natural order, in place, on the arrays whose addresses are at LS 0x1A850
 * (real) and 0x1A840 (imaginary). Everything but the FFT stays lifted.
 *
 * A plain iterative radix-2 FFT (bit-reversal, then log2 N butterfly stages
 * with each stage's twiddles contiguous). Floats, big-endian in LS. */
namespace {
constexpr int kFftN = 1024, kFftLog = 10;
constexpr uint32_t kFftRePtr = 0x1A850, kFftImPtr = 0x1A840;

struct FftTables {
    uint16_t rev[kFftN];
    float wr[kFftN], wi[kFftN];   /* stage with half-length h: entries [h, 2h) */
    FftTables()
    {
        for (int k = 0; k < kFftN; k++) {
            int r = 0;
            for (int b = 0; b < kFftLog; b++) r |= ((k >> b) & 1) << (kFftLog - 1 - b);
            rev[k] = (uint16_t)r;
        }
        for (int h = 1; h < kFftN; h <<= 1)
            for (int j = 0; j < h; j++) {
                const double a = -3.14159265358979323846 * j / h;
                wr[h + j] = (float)std::cos(a); wi[h + j] = (float)std::sin(a);
            }
    }
};
const FftTables g_ft;

uint32_t ls_word(spu_context* c, uint32_t a) { const uint8_t* p = ls(c, a); return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

void fft1024(float* re, float* im)
{
    for (int k = 0; k < kFftN; k++) {
        const int r = g_ft.rev[k];
        if (r > k) { std::swap(re[k], re[r]); std::swap(im[k], im[r]); }
    }
    for (int h = 1; h < kFftN; h <<= 1) {
        const float* wr = g_ft.wr + h;
        const float* wi = g_ft.wi + h;
        for (int i = 0; i < kFftN; i += 2 * h) {
            float* ar = re + i; float* ai = im + i;
            float* br = ar + h; float* bi = ai + h;
            for (int j = 0; j < h; j++) {
                const float tr = br[j] * wr[j] - bi[j] * wi[j];
                const float ti = br[j] * wi[j] + bi[j] * wr[j];
                br[j] = ar[j] - tr; bi[j] = ai[j] - ti;
                ar[j] += tr; ai[j] += ti;
            }
        }
    }
}

void fft_load(spu_context* c, uint32_t re_at, uint32_t im_at, float* re, float* im)
{
    for (int k = 0; k < kFftN; k++) { re[k] = ls_get_f32(ls(c, re_at + 4u * k)); im[k] = ls_get_f32(ls(c, im_at + 4u * k)); }
}

/* n floats of nothing but zeros? */
bool silent(const uint8_t* p, uint32_t n)
{
    for (uint32_t at = 0; at < n; at += 16) {
        uint32_t w[16], any = 0;
        memcpy(w, p + 4 * at, sizeof w);
        for (int i = 0; i < 16; i++) any |= w[i];
        if (any) return false;
    }
    return true;
}

struct FftPending { Stats* st = nullptr; uint32_t re_at = 0, im_at = 0; };
thread_local FftPending t_fft;
thread_local float t_fft_re[kFftN], t_fft_im[kFftN];

/* Both entries: transform the arrays the pointers name. real_in: the input's
 * imaginary part is taken as zero (the routine never reads that array). */
int fft_entry(spu_context* ctx, Stats& st, bool real_in)
{
    if (!g_mode || st.off) return 0;
    const uint32_t re_at = ls_word(ctx, kFftRePtr) & SPU_LS_MASK, im_at = ls_word(ctx, kFftImPtr) & SPU_LS_MASK;
    if (g_mode == 2 && re_at + 4 * kFftN <= SPU_LS_SIZE && im_at + 4 * kFftN <= SPU_LS_SIZE &&
        silent(ls(ctx, re_at), kFftN) && (real_in || silent(ls(ctx, im_at), kFftN))) {
        if (real_in) memset(ls(ctx, im_at), 0, 4 * kFftN);   /* not read, but an output */
        return 1;
    }
    float* const re = t_fft_re; float* const im = t_fft_im;
    fft_load(ctx, re_at, im_at, re, im);
    if (real_in) std::memset(im, 0, sizeof t_fft_im);
    fft1024(re, im);
    if (g_mode == 1) {
        /* Shadow: the lifted FFT runs; the code after it compares. */
        t_fft.st = &st; t_fft.re_at = re_at; t_fft.im_at = im_at;
        return 0;
    }
    for (int k = 0; k < kFftN; k++) { ls_put_f32(ls(ctx, re_at + 4u * k), re[k]); ls_put_f32(ls(ctx, im_at + 4u * k), im[k]); }
    return 1;
}

int fft_done(spu_context* ctx)
{
    FftPending& pd = t_fft;
    if (!pd.st) return 0;
    Stats& st = *pd.st;
    pd.st = nullptr;
    float got[2 * kFftN], ours[2 * kFftN];
    for (int k = 0; k < kFftN; k++) {
        got[k] = ls_get_f32(ls(ctx, pd.re_at + 4u * k)); got[kFftN + k] = ls_get_f32(ls(ctx, pd.im_at + 4u * k));
        ours[k] = t_fft_re[k]; ours[kFftN + k] = t_fft_im[k];
    }
    uint8_t be[8 * kFftN];
    for (int k = 0; k < 2 * kFftN; k++) ls_put_f32(be + 4 * k, got[k]);
    shadow_note(st, rel_rms(be, ours, 2 * kFftN));
    return 0;
}
}  // namespace

extern "C" int hdfury_msmix_fft(spu_context* ctx) { return fft_entry(ctx, g_fft, false); }

/* Shadow only: 0x4D70 follows the FFT in the output stage; compare. */
extern "C" int hdfury_msmix_fft_done(spu_context* ctx) { return fft_done(ctx); }

/* ---- the real-input FFT (0x5B90) ---------------------------------------------
 * The forward side of the frequency-domain mix. 0x5C70 stores the two array
 * addresses at 0x1A850/0x1A840 and, for one of its modes (r6 = -1), runs
 * 0x5D88: 0x5B90, then a pass (0x5DB0 on) that reads the spectrum. 0x5B90 is
 * the same 1024-point forward DFT as 0x5560 except that its first stage never
 * reads the imaginary array: a real signal's transform. After it returns only
 * r1 and r80 are read before being written, and the FFT touches neither. */
extern "C" int hdfury_msmix_rfft(spu_context* ctx) { return fft_entry(ctx, g_rfft, true); }

/* Shadow only: 0x5DB0 is the first code after the real-input FFT; compare. */
extern "C" int hdfury_msmix_rfft_done(spu_context* ctx) { return fft_done(ctx); }
