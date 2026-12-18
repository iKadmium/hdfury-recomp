// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_race.cpp -- a race's pipelines, built while it loads.
 *
 * The game reads each model it is about to use out of its archives
 * (hdfury_catalogue_watch). As they arrive, the pipelines their materials
 * can need are described (the shader catalogue, live) and built on the
 * game's own device into its pipeline cache, so the race's first draws find
 * them there instead of compiling mid-race. Only what the race loads: its
 * track, the ships on its grid, and what they share (unless those were
 * prepared already: shader_race.h).
 */
#include "shader_race.h"
#include "shader_catalogue.h"

#include "rsx_vk_pipeline_list.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern "C" int rsx_vk_build_device(rsx_vkpl_device* d);   /* patch 0061 */

namespace {
std::atomic<bool> g_shared_ready{false};
std::atomic<unsigned> g_pending{0};

void run(std::string usrdir)
{
#ifdef _WIN32
    (void)0;
#endif
    std::vector<std::string> waiting;
    std::set<std::string> done;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        for (std::string& m : hdfury_catalogue_loaded_models()) {
            if (done.count(m)) continue;
            /* the shared models: already built, when the player chose to */
            if (g_shared_ready && hdfury_catalogue_group(m) == CatalogueGroup::Shared) { done.insert(m); continue; }
            waiting.push_back(std::move(m));
        }
        g_pending = (unsigned)waiting.size();
        if (waiting.empty()) continue;
        rsx_vkpl_device dev{};
        if (rsx_vk_build_device(&dev) != 0) continue;   /* no device yet: keep them */
        /* a little later: the rest of a batch is usually still loading */
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        for (std::string& m : hdfury_catalogue_loaded_models())
            if (!done.count(m) && !(g_shared_ready && hdfury_catalogue_group(m) == CatalogueGroup::Shared)) waiting.push_back(std::move(m));
        const std::set<std::string> batch(waiting.begin(), waiting.end());
        waiting.clear();
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> list;
        ShaderCatalogueStats s;
        const bool ok = hdfury_shader_catalogue(usrdir, [&](const std::string& n) { return batch.count(n) != 0; }, &list, &s, true);
        const auto t1 = std::chrono::steady_clock::now();
        unsigned built = 0;
        if (ok && !list.empty()) {
            const unsigned hw = std::thread::hardware_concurrency();
            dev.threads = hw > 3 ? hw / 2 : 1;   /* the game is loading meanwhile */
            const void* lists[1] = { list.data() };
            const size_t sizes[1] = { list.size() };
            rsx_vkpl_build_on(&dev, lists, sizes, 1, nullptr, &built);
        }
        const auto t2 = std::chrono::steady_clock::now();
        done.insert(batch.begin(), batch.end());
        g_pending = 0;
        unsigned tracks = 0, ships = 0;
        for (const std::string& m : batch)
            switch (hdfury_catalogue_group(m)) {
            case CatalogueGroup::Track: tracks++; break;
            case CatalogueGroup::Ship: ships++; break;
            default: break;
            }
        std::printf("[shaders] loading: %zu models (%u track, %u ship), %u pipelines described in %.1f s (archives %.1f, "
                    "translating %.1f, describing %.1f), %u built in %.1f s\n",
                    batch.size(), tracks, ships, s.pipelines, std::chrono::duration<double>(t1 - t0).count(),
                    s.files_s, s.translate_s, s.describe_s, built, std::chrono::duration<double>(t2 - t1).count());
        std::fflush(stdout);
    }
}
}  // namespace

void hdfury_race_shaders_start(const std::string& usrdir)
{
    if (const char* e = std::getenv("HDFURY_RACE_SHADERS"); e && *e == '0') return;
    if (!hdfury_catalogue_watch(usrdir)) return;
    std::thread(run, usrdir).detach();
}

void hdfury_race_shaders_shared_ready(bool ready) { g_shared_ready = ready; }
unsigned hdfury_race_shaders_pending() { return g_pending; }
