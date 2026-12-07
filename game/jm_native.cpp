/*
 * jm_native.cpp -- native shortcuts for the Wws job manager (SPURS policy
 * module, image 360460871) that every SPURS workload in the game runs under.
 *
 * Its context switch is self-generating code: before and after a job it
 * writes a 76-instruction routine to LS 0x3FEC0 -- stqa (save) or lqa
 * (restore) of r0..r75 to/from 0x3F9C0 + 16 n, then bi $r79 -- from a
 * template, and calls it with brasl $r79. On an SPU that is nearly free; here
 * code written to local store runs through the self-modifying-code path and
 * the interpreter, ~4-5 us of host time per job (~37k Edge jobs a second in a
 * race). A call to 0x3FEC0 whose routine is one of the two is done natively.
 *
 * HDFURY_JM_NATIVE=0 turns it off.
 */
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <chrono>
#include <cstdio>
#include <string>

#include "spu_context.h"

namespace {
constexpr int kJmImage = 360460871;
constexpr uint32_t kStub = 0x3FEC0, kSave = 0x3F9C0, kRegs = 76;

inline uint32_t ls32(const spu_context* c, uint32_t a)
{
    const uint8_t* p = c->ls + (a & (SPU_LS_SIZE - 1));
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* 0 = not one of the two routines, 1 = save (stqa), 2 = restore (lqa). The
 * routine is "op $rN, 0x3F9C0 + 16 N" for N = 0..75, then bi $r79. */
int stub_kind(const spu_context* c)
{
    const uint32_t w0 = ls32(c, kStub);
    const uint32_t op = w0 & 0xFF800000u;
    if (w0 != 0x20FF3800u && w0 != 0x30FF3800u) return 0;
    for (uint32_t n : { 1u, 37u, 75u }) {
        const uint32_t want = op | ((((kSave + 16 * n) >> 2) & 0xFFFF) << 7) | n;
        if (ls32(c, kStub + 4 * n) != want) return 0;
    }
    if (ls32(c, kStub + 4 * kRegs) != 0x35002780u) return 0;   /* bi $r79 */
    return w0 == 0x20FF3800u ? 1 : 2;
}


/* HDFURY_JM_LSDUMP=<prefix>,<count> (diagnostic): at the job manager's call
 * into an Edge job (LS 0x4030, Edge's header at 0x4000), save the local store
 * and the registers to <prefix>_<k>.bin, for <count> jobs spread 1 s apart. */
void jm_lsdump(const spu_context* ctx)
{
    static int left = -1; static std::string prefix; static int k = 0;
    static std::chrono::steady_clock::time_point last;
    if (left < 0) {
        left = 0;
        if (const char* e = getenv("HDFURY_JM_LSDUMP")) {
            std::string s(e); const size_t c = s.find(',');
            if (c != std::string::npos) { prefix = s.substr(0, c); left = atoi(s.c_str() + c + 1); }
        }
    }
    if (left <= 0 || ctx->pc != 0x4030) return;
    if (ls32(ctx, 0x4000) != 0x42FA3C02u || ls32(ctx, 0x4004) != 0x43CFDC82u) return;
    const auto now = std::chrono::steady_clock::now();
    if (k && now - last < std::chrono::seconds(1)) return;
    last = now;
    char path[512]; snprintf(path, sizeof path, "%s_%d.bin", prefix.c_str(), k++);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(ctx->ls, 1, SPU_LS_SIZE, f);
        for (int r = 0; r < 128; r++) for (int w = 0; w < 4; w++) { uint32_t v = ctx->gpr[r]._u32[w]; fwrite(&v, 4, 1, f); }
        fclose(f);
        fprintf(stderr, "[jm-native] dumped an Edge job entry -> %s" "\n", path);
    }
    left--;
}

int g_on = -1;
unsigned long long g_done = 0;
}  // namespace

/* Called by the port's SPU branch hook for the job manager's image. Returns 1
 * when the callee's work was done here. */
extern "C" int hdfury_jm_hook(spu_context* ctx)
{
    if (g_on < 0) { const char* e = getenv("HDFURY_JM_NATIVE"); g_on = !(e && *e == '0'); }
    if (ctx->image_id == kJmImage) jm_lsdump(ctx);
    if (!g_on || ctx->image_id != kJmImage || ctx->pc != kStub) return 0;
    const int kind = stub_kind(ctx);
    if (!kind) return 0;
    uint8_t* area = ctx->ls + kSave;
    for (uint32_t n = 0; n < kRegs; n++) {
        uint8_t* q = area + 16 * n;
        if (kind == 1) {
            for (int w = 0; w < 4; w++) {
                const uint32_t v = ctx->gpr[n]._u32[w];
                q[4 * w] = (uint8_t)(v >> 24); q[4 * w + 1] = (uint8_t)(v >> 16); q[4 * w + 2] = (uint8_t)(v >> 8); q[4 * w + 3] = (uint8_t)v;
            }
        } else {
            for (int w = 0; w < 4; w++)
                ctx->gpr[n]._u32[w] = (uint32_t)q[4 * w] << 24 | (uint32_t)q[4 * w + 1] << 16 | (uint32_t)q[4 * w + 2] << 8 | q[4 * w + 3];
        }
    }
    g_done++;
    {   /* every 10 s: how many context switches were done here */
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last >= std::chrono::seconds(10)) { last = now; fprintf(stderr, "[jm-native] %llu context switches native\n", g_done); }
    }
    ctx->pc = ctx->gpr[79]._u32[0] & SPU_LS_MASK;   /* bi $r79 */
    return 1;
}
