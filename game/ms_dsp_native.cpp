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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "spu_context.h"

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

struct Init {
    Init()
    {
        const char* e = getenv("HDFURY_MSDSP_TRACE");
        if (!e || !*e) return;
        snprintf(g_prefix, sizeof g_prefix, "%s", e);
        g_last = std::chrono::steady_clock::now();
        g_spu_branch_hook = trace_hook;
        fprintf(stderr, "[msdsp] tracing plugin calls -> %s_*\n", g_prefix);
    }
} g_init;
}  // namespace
