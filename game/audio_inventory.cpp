// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Audio inventory: what the MultiStream mixer SPU reads.
 *
 * HDFURY_AUDIO_GETS=<prefix>,<image id>: every DMA GET the SPU image <image
 * id> makes is counted by (ea, size, lsa), and the busiest are printed every
 * 10 s. Blocks of 1 KB or less are saved to <prefix>_<ea>_<size>_<k>.bin the
 * first time they are seen and each time their contents change (up to 8
 * versions each), so the DSP plugins' parameter blocks, which the game writes
 * into main memory (cellMSCoreGetDSPParamAddr), can be found and followed.
 *
 * Diagnostic only: nothing here changes what the game does.
 */
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

#include "spu_context.h"

extern "C" void (*volatile g_spu_get_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t);

namespace {
struct Key {
    uint32_t ea, size, lsa;
    bool operator<(const Key& o) const { return std::tie(ea, size, lsa) < std::tie(o.ea, o.size, o.lsa); }
};
struct Seen { unsigned long long n = 0; std::vector<uint8_t> last; int versions = 0; };

std::mutex g_mu;
std::map<Key, Seen> g_seen;
char g_prefix[400];
int g_image = -1;
std::chrono::steady_clock::time_point g_last;

void report_locked()
{
    std::vector<std::pair<unsigned long long, Key>> v;
    for (auto& kv : g_seen) v.push_back({ kv.second.n, kv.first });
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    fprintf(stderr, "[audio-gets] %zu distinct GETs by image %d; busiest:\n", v.size(), g_image);
    for (size_t i = 0; i < v.size() && i < 30; i++)
        fprintf(stderr, "[audio-gets]   %10llu  ea 0x%08X size %6u lsa 0x%05X  (%d versions saved)\n", v[i].first,
                v[i].second.ea, v[i].second.size, v[i].second.lsa, g_seen[v[i].second].versions);
    fflush(stderr);
}

void audio_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (!ctx || (int)ctx->image_id != g_image) return;
    const Key k{ ea, size, (uint32_t)(ls - ctx->ls) };
    std::lock_guard<std::mutex> lock(g_mu);
    Seen& s = g_seen[k];
    s.n++;
    if (size > 1024 && s.n == 1) {
        static int logged;
        if (logged++ < 300)
            fprintf(stderr, "[audio-gets] large GET ea 0x%08X size %u -> lsa 0x%05X (first bytes %02X%02X%02X%02X %02X%02X%02X%02X)\n",
                    ea, size, k.lsa, ls[0], ls[1], ls[2], ls[3], ls[4], ls[5], ls[6], ls[7]);
    }
    if (size <= 1024 && s.versions < 8 && (s.last.size() != size || memcmp(s.last.data(), ls, size))) {
        s.last.assign(ls, ls + size);
        char path[520];
        snprintf(path, sizeof path, "%s_%08X_%u_%d.bin", g_prefix, ea, size, s.versions++);
        if (FILE* f = fopen(path, "wb")) { fwrite(ls, 1, size, f); fclose(f); }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last >= std::chrono::seconds(10)) { g_last = now; report_locked(); }
}

struct Init {
    Init()
    {
        const char* e = getenv("HDFURY_AUDIO_GETS");
        if (!e) return;
        const char* c = strchr(e, ',');
        if (!c) return;
        snprintf(g_prefix, sizeof g_prefix, "%.*s", (int)(c - e), e);
        g_image = atoi(c + 1);
        g_last = std::chrono::steady_clock::now();
        g_audio_get_hook = audio_get;
        if (!g_spu_get_observer) g_spu_get_observer = audio_get;
        fprintf(stderr, "[audio-gets] on: image %d -> %s_*\n", g_image, g_prefix);
    }
} g_init;
}  // namespace

extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t) = nullptr;
