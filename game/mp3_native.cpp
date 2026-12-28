/*
 * mp3_native.cpp -- the game's music decoding (SCEA LibMP3 1.32,
 * ps3/libmp3) on the host with minimp3, instead of LibMP3's SPU jobs.
 *
 * The port owns LibMP3's two entry points (docs/SPU_JOBS.md, "LibMP3"):
 *   guest 0x005C1500  feed(stream, data, size <= 8192): MP3 bytes in; the
 *                     stream record (132 bytes) gets +0x8 = size, +0xC = 0.
 *   guest 0x005C13C8  decode_frame(stream, pcm, &count, &pos): one MP3 frame
 *                     out, through a "LibMP3 stereo job" (55 KB SPU module):
 *                     1152 samples of 2 channels, big-endian float, count =
 *                     2304; pos = the record's +0xC; returns 1 when the fed
 *                     chunk is used up (feed more), else 0. For a surround
 *                     stream (the record's byte +1) a "LibMP3 surround job"
 *                     (105 KB) follows: 6 channels, count = 6912.
 * The game has two files of every tune, 48 kHz joint-stereo MP3: a stereo
 * one, and a surround one whose 5.1 the surround job rebuilds from MP3
 * Surround side data (channels 0/1 front left/right, 2 centre, 3 LFE, 4/5
 * surrounds). It plays the one for the system it is told of: here stereo
 * (main.cpp, cellAudioOut_host_stereo_only). With HDFURY_SURROUND=1 it plays
 * the surround files, and the native path writes their stereo layer, another
 * mix than the stereo file's, into channels 0/1 and silence into the rest.
 *
 * HDFURY_MP3=native (default) | shadow | 0:
 *   native  decode here; the jobs never run.
 *   shadow  the game's jobs decode as before, and so does minimp3 on the
 *           same bytes; every 200 frames: the level of minimp3's L/R
 *           against the jobs' channels 0/1, their correlation, and the lag
 *           (in samples) that aligns them best.
 *   0       the game's jobs only.
 * HDFURY_MP3_LOG=<n>: log the first n feeds and decodes.
 * HDFURY_MP3_STATS=1: decode calls per second, every 5 s, in any mode. Real
 * time is 41.7 (1152-sample frames at 48 kHz). Less in a race is the mixer
 * missing its deadlines on a slow CPU (AUDIO_RATE's late blocks), heard as
 * gaps; it is not tied to the frame rate (docs/SPU_JOBS.md).
 * HDFURY_MP3_GAIN=<x>: a surround stream's output gain (default 1.96, below).
 *
 * minimp3 (CC0) is vendored in external/minimp3 (see its README.md).
 */
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#include "../external/minimp3/minimp3.h"

#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "ppu_recomp.h"

extern uint8_t* vm_base;

void func_005C1500_lifted(ppu_context* ctx);
void func_005C13C8_lifted(ppu_context* ctx);

namespace {

uint32_t be32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
void wr32(uint32_t ea, uint32_t v) { uint8_t* p = vm_base + ea; p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
float bef(uint32_t ea) { uint32_t v = be32(ea); float f; memcpy(&f, &v, 4); return f; }
void wrf(uint32_t ea, float f) { uint32_t v; memcpy(&v, &f, 4); wr32(ea, v); }

enum { MODE_GAME = 0, MODE_SHADOW = 1, MODE_NATIVE = 2 };
int mode()
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("HDFURY_MP3");
        m = (!e || !*e || !strcmp(e, "native")) ? MODE_NATIVE : !strcmp(e, "shadow") ? MODE_SHADOW : MODE_GAME;
        fprintf(stderr, "[mp3] music: %s\n", m == MODE_NATIVE ? "decoded natively (minimp3)" :
                m == MODE_SHADOW ? "the game's SPU jobs, shadowed by minimp3" : "the game's SPU jobs");
    }
    return m;
}

int log_left(int which)
{
    static int left[2] = { -1, -1 };
    if (left[which] < 0) { const char* e = getenv("HDFURY_MP3_LOG"); left[which] = e ? atoi(e) : 0; }
    return left[which] > 0 ? left[which]-- : 0;
}

constexpr int kStreams = 8;
constexpr int kFrame = 1152;
constexpr int kOutCh = 6;

/* A surround file's stereo layer is ~0.51 of the level a stereo listener got from
 * the jobs' 5.1 through the standard downmix (front + 0.707 centre + 0.707
 * surround), steady across tracks (shadow mode measured 0.50-0.52); the gain
 * puts the music back where it was against the sound effects.
 * HDFURY_MP3_GAIN overrides it. */
float out_gain()
{
    static float g = -1.0f;
    if (g < 0.0f) { const char* e = getenv("HDFURY_MP3_GAIN"); g = (e && *e) ? (float)atof(e) : 1.96f; }
    return g;
}

struct Stream {
    mp3dec_t dec;
    bool init = false;
    std::vector<uint8_t> in;          /* fed bytes not yet decoded */
    size_t rd = 0;
    uint32_t chunk = 0, used = 0;     /* the last fed chunk's size and how much of it is consumed */
    float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    /* shadow statistics */
    std::vector<float> nat, job;      /* left channel, for the lag search */
    double s_nn = 0, s_jj = 0, s_nj = 0, s_itu = 0, s_host = 0;
    unsigned frames = 0;
};
Stream g_s[kStreams];
std::mutex g_lock;

/* The stream's record (132 bytes), as decode_frame finds it; 0 if the index
 * is out of range. r2 is the caller's TOC (LibMP3 shares the main one). */
uint32_t record_of(ppu_context* ctx, uint32_t idx)
{
    const uint32_t t = be32((uint32_t)ctx->gpr[2] + 0x1610u);
    if (be32(be32(t - 0x8000u)) <= idx) return 0;
    return be32(be32(t - 0x7FFCu)) + idx * 132u;
}

/* The channels a frame is asked for in: 6 of a surround stream, else 2. */
int channels_of(uint32_t rec) { return vm_base[rec + 1] ? kOutCh : 2; }

/* One frame from the stream's bytes: samples per channel (0 when it needs
 * more input), into s.pcm; channels in *ch. */
int decode_one(Stream& s, int* ch)
{
    if (!s.init) { mp3dec_init(&s.dec); s.init = true; }
    for (;;) {
        const size_t avail = s.in.size() - s.rd;
        if (!avail) return 0;
        mp3dec_frame_info_t info;
        const int n = mp3dec_decode_frame(&s.dec, s.in.data() + s.rd, (int)avail, s.pcm, &info);
        if (!info.frame_bytes) return 0;              /* not a whole frame yet */
        s.rd += (size_t)info.frame_bytes;
        s.used += (uint32_t)info.frame_bytes;
        if (n) { *ch = info.channels; return n; }
        /* skipped data (a tag, garbage) or a frame with no output yet */
    }
}

void feed_bytes(Stream& s, uint32_t data, uint32_t size)
{
    if (s.rd > 65536) { s.in.erase(s.in.begin(), s.in.begin() + (long)s.rd); s.rd = 0; }
    s.in.insert(s.in.end(), vm_base + data, vm_base + data + size);
    s.chunk = size;
    s.used = 0;
}

void shadow_compare(Stream& s, uint32_t pcm, int n, int ch, int idx, int out)
{
    for (int i = 0; i < n; i++) {
        const float nl = s.pcm[i * ch], nr = s.pcm[i * ch + (ch > 1)];
        const float jl = bef(pcm + 4u * (uint32_t)(i * out)), jr = bef(pcm + 4u * (uint32_t)(i * out + 1));
        s.s_nn += (double)nl * nl + (double)nr * nr;
        s.s_jj += (double)jl * jl + (double)jr * jr;
        s.s_nj += (double)nl * jl + (double)nr * jr;
        s.nat.push_back(nl); s.job.push_back(jl);
        float c[kOutCh] = {};
        for (int k = 0; k < out; k++) c[k] = bef(pcm + 4u * (uint32_t)(i * out + k));
        /* what a stereo listener gets from the 5.1: the standard downmix (LFE
         * dropped), and the one this port's cellAudio applies */
        const double il = c[0] + 0.707 * c[2] + 0.707 * c[4], ir = c[1] + 0.707 * c[2] + 0.707 * c[5];
        const double hl = c[0] + 0.707 * c[2] + 0.5 * c[3] + 0.5 * c[4], hr = c[1] + 0.707 * c[2] + 0.5 * c[3] + 0.5 * c[5];
        s.s_itu += il * il + ir * ir;
        s.s_host += hl * hl + hr * hr;
    }
    if (++s.frames % 200) return;
    /* the lag (native ahead by L samples) that best aligns the two left channels */
    int best = 0; double bc = -2;
    for (int lag = -2400; lag <= 2400; lag += 1) {
        double nj = 0, nn = 0, jj = 0;
        for (size_t i = 2400; i + 2400 < s.nat.size(); i += 4) {
            const double a = s.nat[i + (size_t)lag], b = s.job[i];
            nj += a * b; nn += a * a; jj += b * b;
        }
        const double c = (nn > 0 && jj > 0) ? nj / std::sqrt(nn * jj) : -2;
        if (c > bc) { bc = c; best = lag; }
    }
    fprintf(stderr, "[mp3] shadow stream %d: level native vs standard downmix %.3f, vs this port's downmix %.3f\n", idx,
            s.s_itu > 0 ? std::sqrt(s.s_nn / s.s_itu) : 0.0, s.s_host > 0 ? std::sqrt(s.s_nn / s.s_host) : 0.0);
    s.s_itu = s.s_host = 0;
    fprintf(stderr, "[mp3] shadow stream %d, %u frames: level native/job %.3f, correlation at lag 0 %.4f, best lag %d samples (correlation %.4f)\n",
            idx, s.frames, s.s_jj > 0 ? std::sqrt(s.s_nn / s.s_jj) : 0.0,
            (s.s_nn > 0 && s.s_jj > 0) ? s.s_nj / std::sqrt(s.s_nn * s.s_jj) : 0.0, best, bc);
    s.s_nn = s.s_jj = s.s_nj = 0;
    s.nat.clear(); s.job.clear();
}

}  // namespace

void (func_005C1500)(ppu_context* ctx)
{
    const uint32_t idx = (uint32_t)ctx->gpr[3], data = (uint32_t)ctx->gpr[4], size = (uint32_t)ctx->gpr[5];
    const int m = mode();
    func_005C1500_lifted(ctx);       /* the record's bookkeeping (and LibMP3's own copy, unused natively) */
    if (m != MODE_GAME && (int32_t)ctx->gpr[3] == 0 && idx < kStreams && size && size <= 8192) {
        std::lock_guard<std::mutex> g(g_lock);
        Stream& s = g_s[idx];
        /* A new track: the stream was reset (its frame count, +0x10, is back
         * to 0) and this chunk is its first. Drop what was left of the old
         * one and start the decoder afresh. */
        const uint32_t rec = record_of(ctx, idx);
        if (rec && be32(rec + 0x10) == 0) {
            s.in.clear(); s.rd = 0; s.init = false;
            s.nat.clear(); s.job.clear(); s.s_nn = s.s_jj = s.s_nj = 0;
        }
        feed_bytes(s, data, size);
    }
    if (log_left(0)) {
        const uint32_t rec = record_of(ctx, idx);
        fprintf(stderr, "[mp3] feed stream %u data 0x%08X size %u first %08X -> %d | rec+0 %02X +8 %u +C %u +10 %u +14 %08X +18 %08X lr %08llX\n",
                idx, data, size, be32(data), (int)(int32_t)ctx->gpr[3], rec ? vm_base[rec] : 0, rec ? be32(rec + 8) : 0,
                rec ? be32(rec + 12) : 0, rec ? be32(rec + 16) : 0, rec ? be32(rec + 20) : 0, rec ? be32(rec + 24) : 0,
                (unsigned long long)ctx->lr);
    }
}

void (func_005C13C8)(ppu_context* ctx)
{
    const uint32_t idx = (uint32_t)ctx->gpr[3], pcm = (uint32_t)ctx->gpr[4];
    const uint32_t pcount = (uint32_t)ctx->gpr[5], ppos = (uint32_t)ctx->gpr[6];
    const int m = mode();
    static const bool stats = getenv("HDFURY_MP3_STATS") != nullptr;
    if (stats) {   /* decode calls per second, in every mode */
        static unsigned n = 0; static unsigned long long t0 = 0;
        const unsigned long long now = (unsigned long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (!t0) t0 = now;
        n++;
        if (now - t0 >= 5000) { fprintf(stderr, "[mp3] rate: %.1f decode calls/s\n", n * 1000.0 / (double)(now - t0)); n = 0; t0 = now; }
    }
    const uint32_t rec = record_of(ctx, idx);
    if (m == MODE_GAME || idx >= kStreams || !rec || (pcm & 15u)) {
        func_005C13C8_lifted(ctx);
        return;
    }
    if (m == MODE_SHADOW) {
        func_005C13C8_lifted(ctx);
        std::lock_guard<std::mutex> g(g_lock);
        int ch = 2;
        const int n = decode_one(g_s[idx], &ch);
        const int out = channels_of(rec);
        if (n && be32(pcount) == (uint32_t)(n * out)) shadow_compare(g_s[idx], pcm, n, ch, (int)idx, out);
        return;
    }
    /* native */
    if (!vm_base[rec]) {                       /* the stream is not active: as LibMP3 answers */
        wr32(pcount, 0);
        ctx->gpr[3] = 0;
        return;
    }
    std::lock_guard<std::mutex> g(g_lock);
    Stream& s = g_s[idx];
    int ch = 2;
    const int n = decode_one(s, &ch), out = channels_of(rec);
    const float gain = out == 2 ? 1.0f : out_gain();
    for (int i = 0; i < n; i++) {
        const float l = s.pcm[i * ch], r = s.pcm[i * ch + (ch > 1)];
        const uint32_t o = pcm + 4u * (uint32_t)(i * out);
        wrf(o, l * gain); wrf(o + 4, r * gain);
        for (int c = 2; c < out; c++) wrf(o + 4u * (uint32_t)c, 0.0f);
    }
    /* The record as LibMP3 leaves it: +0xC how much of the chunk is used,
     * +0x10 frames decoded; ask for more input once this chunk cannot hold
     * another frame. */
    const uint32_t size = be32(rec + 0x8);
    const size_t left = s.in.size() - s.rd;
    const uint32_t used = s.used < size ? s.used : size;
    wr32(rec + 0xC, (n && left >= 1441) ? used : size);
    wr32(rec + 0x10, be32(rec + 0x10) + 1);
    wr32(pcount, (uint32_t)(n * out));
    wr32(ppos, be32(rec + 0xC));
    ctx->gpr[3] = be32(rec + 0xC) >= size ? 1u : 0u;
    if (log_left(1))
        fprintf(stderr, "[mp3] native decode stream %u: %d samples x %d ch, out %d, %zu bytes left -> %d\n", idx, n, ch, out, left,
                (int)ctx->gpr[3]);
}
