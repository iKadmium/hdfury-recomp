/*
 * live_rcs.cpp -- the renderer's "draw this list on the SPU" path (guest
 * 0x003A8190), owned by the port (docs/SPU_JOBS.md, LiveRcsBlackBox).
 *
 * For now it passes through. HDFURY_RCS_LOG=<n> logs the first n calls'
 * arguments; with HDFURY_RCS_DUMP=<file> also 4 KB of each one's stream.
 *
 */
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "ppu_recomp.h"

void func_003A8190_lifted(ppu_context* ctx);

namespace {
std::atomic<int> g_log{-1};
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
}  // namespace

void (func_003A8190)(ppu_context* ctx)
{
    int left = g_log.load(std::memory_order_relaxed);
    if (left < 0) { const char* e = getenv("HDFURY_RCS_LOG"); g_log.compare_exchange_strong(left, e ? atoi(e) : 0); left = g_log.load(); }
    if (left > 0 && g_log.fetch_sub(1) > 0) {
        const uint32_t list = (uint32_t)ctx->gpr[4], R = (uint32_t)ctx->gpr[5];
        fprintf(stderr, "[rcs] r3=%08X list=%08X R=%08X r6=%08X r7=%08X lr=%08X R+0x154=%08X\n",
                (uint32_t)ctx->gpr[3], list, R, (uint32_t)ctx->gpr[6], (uint32_t)ctx->gpr[7], (uint32_t)ctx->lr, R ? rd32(R + 0x154) : 0);
        if (list && list < 0xF0000000u) {
            fprintf(stderr, "[rcs]   list:");
            for (int i = 0; i < 24; i++) fprintf(stderr, " %08X", rd32(list + 4 * i));
            fprintf(stderr, "\n");
        }
        static FILE* df = [] { const char* e = getenv("HDFURY_RCS_DUMP"); return e ? fopen(e, "wb") : nullptr; }();
        if (df && list && list < 0xF0000000u) {   /* u32 list EA, then 4 KB of the stream as it is (big-endian) */
            fwrite(&list, 4, 1, df); fwrite(vm_base + list, 1, 4096, df); fflush(df);
        }
        const uint32_t g = R ? rd32(R + 0x154) : 0;
        if (g && g < 0xF0000000u) fprintf(stderr, "[rcs]   gcm ctx: begin %08X end %08X cur %08X cb %08X\n", rd32(g), rd32(g + 4), rd32(g + 8), rd32(g + 12));
    }
    func_003A8190_lifted(ctx);
}
