// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_race.cpp -- a race's pipelines, built while it loads.
 *
 * The game reads each model it is about to use out of its archives
 * (hdfury_catalogue_watch); every model a race uses is read before its first
 * frame is drawn. On that read, the pipelines the model's materials can need
 * are described (the shader catalogue, live) and built on the game's own
 * device into its pipeline cache, and the read waits until they are: the
 * loading screen is held a little longer instead of the race compiling them
 * as it goes. Only what the game loads: its track, the ships on its grid,
 * and what every race shares (unless those were prepared already).
 * Meanwhile the overlay shows "Building shaders, x of n".
 */
#include "shader_race.h"
#include "shader_catalogue.h"

#include "rsx_vk_pipeline_list.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern "C" int rsx_vk_build_device(rsx_vkpl_device* d);   /* patch 0061 */

namespace {
std::string g_usrdir;
std::atomic<bool> g_shared_ready{false};
std::function<void(unsigned, unsigned)> g_progress;

std::mutex g_mu;
std::condition_variable g_cv;          /* the preparer: work; readers: a model done */
std::deque<std::string> g_queue;
std::set<std::string> g_done;
unsigned g_total = 0, g_built = 0;     /* this loading's pipelines: described, built */
std::chrono::steady_clock::time_point g_last;

constexpr auto kHoldAtMost = std::chrono::seconds(120);   /* never hold the game longer */

void report(unsigned done, unsigned total)
{
    if (g_progress) g_progress(done, total);
}

bool wanted(const std::string& m)
{
    return !(g_shared_ready && hdfury_catalogue_group(m) == CatalogueGroup::Shared);
}

/* On the game's reading thread: queue the model and wait for it. */
void on_model(const std::string& m)
{
    if (!wanted(m)) return;
    rsx_vkpl_device dev{};
    if (rsx_vk_build_device(&dev) != 0) return;   /* no device yet (booting): nothing to build on */
    std::unique_lock<std::mutex> lk(g_mu);
    if (g_done.count(m)) return;
    g_queue.push_back(m);
    g_cv.notify_all();
    g_cv.wait_for(lk, kHoldAtMost, [&] { return g_done.count(m) != 0; });
}

void run()
{
    for (;;) {
        std::vector<std::string> batch;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            /* idle: the notice goes once nothing has come for a moment */
            while (g_queue.empty()) {
                if (g_total && std::chrono::steady_clock::now() - g_last > std::chrono::milliseconds(1500)) {
                    g_total = g_built = 0;
                    lk.unlock();
                    report(0, 0);
                    lk.lock();
                }
                g_cv.wait_for(lk, std::chrono::milliseconds(250));
            }
            while (!g_queue.empty()) { batch.push_back(std::move(g_queue.front())); g_queue.pop_front(); }
        }
        const std::set<std::string> want(batch.begin(), batch.end());
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<uint8_t> list;
        ShaderCatalogueStats s;
        const bool ok = hdfury_shader_catalogue(g_usrdir, [&](const std::string& n) { return want.count(n) != 0; }, &list, &s, true);
        const auto t1 = std::chrono::steady_clock::now();
        unsigned built = 0;
        rsx_vkpl_device dev{};
        if (ok && !list.empty() && rsx_vk_build_device(&dev) == 0) {
            unsigned base;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_total += s.pipelines;
                base = g_built;
            }
            report(base, g_total);
            const unsigned hw = std::thread::hardware_concurrency();
            dev.threads = hw > 2 ? hw - 1 : 1;   /* the game waits for this: all but one core */
            struct P { unsigned base, total; } pr{ base, g_total };
            rsx_vkpl_progress prog{};
            prog.user = &pr;
            prog.report = [](void* u, unsigned done, unsigned) {
                const P* p = static_cast<const P*>(u);
                if (done % 16 == 0) report(p->base + done, p->total);
            };
            const void* lists[1] = { list.data() };
            const size_t sizes[1] = { list.size() };
            rsx_vkpl_build_on(&dev, lists, sizes, 1, &prog, &built);
        }
        const auto t2 = std::chrono::steady_clock::now();
        unsigned done_now, total_now;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            g_built += s.pipelines;
            done_now = g_built; total_now = g_total;
            g_done.insert(want.begin(), want.end());
            g_last = std::chrono::steady_clock::now();
        }
        g_cv.notify_all();
        report(done_now, total_now);
        unsigned tracks = 0, ships = 0;
        for (const std::string& m : want)
            switch (hdfury_catalogue_group(m)) {
            case CatalogueGroup::Track: tracks++; break;
            case CatalogueGroup::Ship: ships++; break;
            default: break;
            }
        std::printf("[shaders] loading: %zu models (%u track, %u ship), %u pipelines described in %.1f s (translating %.1f, "
                    "describing %.1f), %u built in %.1f s\n",
                    want.size(), tracks, ships, s.pipelines, std::chrono::duration<double>(t1 - t0).count(),
                    s.translate_s, s.describe_s, built, std::chrono::duration<double>(t2 - t1).count());
        std::fflush(stdout);
    }
}
}  // namespace

void hdfury_race_shaders_start(const std::string& usrdir, std::function<void(unsigned, unsigned)> progress)
{
    if (const char* e = std::getenv("HDFURY_RACE_SHADERS"); e && *e == '0') return;
    g_usrdir = usrdir;
    g_progress = std::move(progress);
    if (!hdfury_catalogue_watch(usrdir, on_model)) return;
    std::thread(run).detach();
}

void hdfury_race_shaders_shared_ready(bool ready) { g_shared_ready = ready; }
