// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_job.cpp -- the game's shaders, built ahead of their first use
 * (shader_job.h).
 *
 * Pipelines come in tiers (CataloguePasses): those any race draws, those
 * Zone events do, and those seldom drawn. One worker, two kinds of work,
 * never during a race:
 *  - A model a race is loading (its Zone tier too, once the race turns out
 *    to be a Zone event: it loads that mode's own models). Every model a race uses is read before its
 *    first frame (hdfury_catalogue_watch); the read waits until the model's
 *    pipelines are built, so the loading screen is held a little longer
 *    instead of the race compiling them as it goes. First, always. The
 *    title's demos are held the same way, until a button is pressed.
 *  - In the menus, the rest, a batch of models at a time, the likeliest to
 *    be wanted first (rank_of): what every race shares; with Settings'
 *    "Everything" the ships and the tracks; the front end; the other modes'
 *    models; then the Zone tier, and the rare one. A race starting stops it mid-batch; it carries
 *    on, from the last batch, the next time the menus are up.
 * Models share most of their pipelines (each is in seven models' lists, on
 * average), so a pipeline built once this run is not built again.
 * A model's pipelines are described by the shader catalogue (live) and
 * built on the game's own device into its pipeline cache. Which models are
 * done is kept beside the cache (shaders-done.txt), for the GPU, driver and
 * catalogue they were built with; a model goes in once a save of the cache
 * that holds its pipelines has finished (the game saves it every few seconds).
 */
#include "shader_job.h"
#include "shader_catalogue.h"
#include "game_screen.h"

#include "hdfury/ui/settings.h"
#include "rsx_render_scale.h"
#include "rsx_shader_spirv.h"
#include "rsx_vk_pipeline_list.h"
#include "rsx_vulkan_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

extern "C" int rsx_vk_build_device(rsx_vkpl_device* d);   /* patch 0061 */

namespace {
using Clock = std::chrono::steady_clock;

std::string g_usrdir;
std::function<void(unsigned, unsigned, bool)> g_progress;

std::mutex g_mu;
std::condition_variable g_cv;                 /* the worker: work; readers: a model done */
std::deque<std::string> g_hold;               /* models a loading race waits on */
std::set<std::string> g_done;                 /* built, and on disk */
std::set<std::string> g_race;                 /* what the race being loaded has read */
bool g_race_zone = false;                     /* and it is a Zone event */
struct Unsaved { std::string model; unsigned saves; };
std::vector<Unsaved> g_unsaved;               /* built; the cache's saves then */
bool g_record_loaded = false;
std::string g_record_path, g_record_key;

constexpr auto kHoldAtMost = std::chrono::seconds(120);   /* never hold the game longer */

void report(unsigned done, unsigned total, bool quiet)
{
    if (g_progress) g_progress(done, total, quiet);
}

/* A model's other tiers (CataloguePasses), as the record and the queues name
 * them: the model's name and the tier's. */
const char kZoneTag[] = " zone", kRareTag[] = " rare";
std::string zone_tier(const std::string& m) { return m + kZoneTag; }
CataloguePasses tier_of(const std::string& m)
{
    auto ends = [&](const char* t) { const size_t n = strlen(t); return m.size() > n && m.compare(m.size() - n, n, t) == 0; };
    return ends(kRareTag) ? CataloguePasses::Rare : ends(kZoneTag) ? CataloguePasses::Zone : CataloguePasses::Race;
}
const char* tag_of(CataloguePasses t) { return t == CataloguePasses::Rare ? kRareTag : t == CataloguePasses::Zone ? kZoneTag : ""; }
bool is_other_tier(const std::string& m) { return tier_of(m) != CataloguePasses::Race; }
std::string model_of(const std::string& m) { return m.substr(0, m.size() - strlen(tag_of(tier_of(m)))); }

bool is_done_locked(const std::string& m)
{
    if (g_done.count(m)) return true;
    for (const Unsaved& u : g_unsaved) if (u.model == m) return true;
    return false;
}

/* ---- the record of what is done ----------------------------------------- */
std::string device_key(const rsx_vkpl_device& d)
{
    auto props = (PFN_vkGetPhysicalDeviceProperties)d.get_instance_proc(d.instance, "vkGetPhysicalDeviceProperties");
    if (!props) return {};
    VkPhysicalDeviceProperties p{};
    props(d.physical_device, &p);
    char uuid[2 * VK_UUID_SIZE + 1];
    for (int i = 0; i < VK_UUID_SIZE; i++) snprintf(uuid + 2 * i, 3, "%02x", p.pipelineCacheUUID[i]);
    /* And what else the shaders are made of: the translator (its cache starts
     * again with another), and the picture's shape against the game's when it
     * is not drawn at the game's own size, which programs that read the pixel
     * position have built in (rsx_fp_decompiler.c, _rsx_wpos). */
    const float sx = rsx_render_scale_x(), sy = rsx_render_scale_y();
    char shape[32] = "own";
    if (sx != 1.0f || sy != 1.0f) snprintf(shape, sizeof shape, "%.9g", (double)(sx / sy));
    char key[320];
    snprintf(key, sizeof key, "hdfury-shaders %u %04x:%04x %08x %s %.24s %s", kCatalogueVersion, p.vendorID, p.deviceID, p.driverVersion, uuid,
             rsx_hlsl_to_spirv_translator(), shape);
    return key;
}

/* Once there is a device: what was done with this one, as it is now. */
void load_record_locked(const rsx_vkpl_device& d)
{
    if (g_record_loaded) return;
    g_record_loaded = true;
    const char* cache = std::getenv("PS3RECOMP_PIPELINE_CACHE");
    if (!cache || !*cache) return;   /* no cache kept: nothing is done for long */
    g_record_path = (std::filesystem::path(cache).parent_path() / "shaders-done.txt").string();
    g_record_key = device_key(d);
    std::ifstream in(g_record_path);
    std::string line;
    if (!std::getline(in, line) || line != g_record_key) return;   /* another GPU, driver, catalogue, translator or shape: from the start */
    while (std::getline(in, line))
        if (!line.empty()) g_done.insert(line);
    std::printf("[shaders] %zu models built already (%s)\n", g_done.size(), g_record_path.c_str());
}

/* Built models whose pipelines a save of the cache has written since (the
 * game saves it every few seconds while it has new ones): into the record. */
void note_saved()
{
    const unsigned saves = rsx_vulkan_backend_pipeline_cache_saves();
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<std::string> models;
    for (auto it = g_unsaved.begin(); it != g_unsaved.end();)
        if (saves > it->saves) { models.push_back(it->model); it = g_unsaved.erase(it); }
        else ++it;
    if (models.empty()) return;
    if (!g_record_path.empty()) {
        std::ifstream in(g_record_path);
        std::string first;
        const bool ours = std::getline(in, first) && first == g_record_key;
        in.close();
        std::ofstream out(g_record_path, ours ? std::ios::app : std::ios::trunc);
        if (!ours) {   /* none yet, or another device's: from the start */
            out << g_record_key << '\n';
            for (const std::string& m : g_done) out << m << '\n';
        }
        for (const std::string& m : models) out << m << '\n';
    }
    for (const std::string& m : models) g_done.insert(m);
}

/* Models just built: the next save of the cache holds them. */
void built(const std::set<std::string>& models)
{
    rsx_vulkan_backend_pipeline_cache_built();   /* the game's next save writes the cache */
    const unsigned saves = rsx_vulkan_backend_pipeline_cache_saves();
    std::lock_guard<std::mutex> lk(g_mu);
    for (const std::string& m : models) g_unsaved.push_back({ m, saves });
}

/* ---- building ------------------------------------------------------------ */
struct Build {
    unsigned described = 0, built = 0;
    bool cancelled = false;
    double describe_s = 0, build_s = 0;
};

std::unordered_set<uint64_t> g_keys;   /* pipelines built this run (the worker's) */

/* The models' pipelines of one tier, onto the game's device. cancel: polled. */
Build build(const std::set<std::string>& models, unsigned threads, unsigned base, unsigned* total, bool quiet,
            const std::function<bool()>& cancel)
{
    Build b;
    rsx_vkpl_device dev{};
    if (rsx_vk_build_device(&dev) != 0) { b.cancelled = true; return b; }
    const auto t0 = Clock::now();
    std::vector<uint8_t> list;
    ShaderCatalogueStats s;
    const CataloguePasses tier = models.empty() ? CataloguePasses::Race : tier_of(*models.begin());   /* one a call */
    const bool ok = hdfury_shader_catalogue(g_usrdir, [&](const std::string& n) { return models.count(n + tag_of(tier)) != 0; }, &list, &s,
                                            true, tier, cancel);
    const auto t1 = Clock::now();
    b.described = s.pipelines;
    if (cancel()) { b.cancelled = true; return b; }
    b.describe_s = std::chrono::duration<double>(t1 - t0).count();
    if (!ok || list.empty()) return b;
    /* HDFURY_SHADER_JOB_DUMP=<dir> (diagnostic): each list built, job-<n>.hdpl */
    if (const char* dir = std::getenv("HDFURY_SHADER_JOB_DUMP"); dir && *dir) {
        static unsigned n;
        char name[32];
        snprintf(name, sizeof name, "/job-%04u.hdpl", n++);
        if (FILE* f = std::fopen((std::string(dir) + name).c_str(), "wb")) { std::fwrite(list.data(), 1, list.size(), f); std::fclose(f); }
        std::string m = "job " + std::to_string(s.pipelines) + " pipelines:";
        for (const std::string& x : models) m += " " + x;
        rsx_vkpl_trace_mark(m.c_str());
    }
    if (!quiet && total) { *total += s.pipelines; report(base, *total, false); }
    struct P { unsigned base, total; bool quiet; const std::function<bool()>* cancel; volatile int stop; } pr{ base, total ? *total : 0, quiet, &cancel, 0 };
    rsx_vkpl_progress prog{};
    prog.user = &pr;
    prog.cancel = &pr.stop;
    prog.report = [](void* u, unsigned done, unsigned) {
        P* p = static_cast<P*>(u);
        if (done % 16 == 0) {
            if ((*p->cancel)()) p->stop = 1;
            if (!p->quiet) report(p->base + done, p->total, false);
        }
    };
    dev.threads = threads;
    std::vector<uint64_t> keys;
    dev.wanted_user = &keys;
    dev.wanted = [](void* u, uint64_t key) {
        if (g_keys.count(key)) return 0;
        static_cast<std::vector<uint64_t>*>(u)->push_back(key);
        return 1;
    };
    const void* lists[1] = { list.data() };
    const size_t sizes[1] = { list.size() };
    rsx_vkpl_build_on(&dev, lists, sizes, 1, &prog, &b.built);
    b.cancelled = pr.stop != 0;
    if (!b.cancelled) g_keys.insert(keys.begin(), keys.end());
    b.build_s = std::chrono::duration<double>(Clock::now() - t1).count();
    return b;
}

/* ---- the plan for the menus ---------------------------------------------- */
/* What is likeliest to be wanted first. */
enum Rank { kEveryDraw, kEveryRace, kShips, kTracks, kFrontEnd, kOtherModes, kZoneTier, kRare };
Rank rank_of(const std::string& m)
{
    if (m == kCatalogueBuiltin) return kEveryDraw;
    if (is_other_tier(m)) return tier_of(m) == CataloguePasses::Zone ? kZoneTier : kRare;
    if (m.find("zone") != std::string::npos || m.find("/detonator/") != std::string::npos) return kOtherModes;   /* Zone, Zone Battle, Detonator */
    if (m.compare(0, 8, "data/fe/") == 0 || (m.find("/fe/") != std::string::npos)) return kFrontEnd;             /* flyers, trophies, the track previews */
    switch (hdfury_catalogue_group(m)) {
    case CatalogueGroup::Ship: return kShips;
    case CatalogueGroup::Track: return kTracks;
    default: return kEveryRace;   /* weapons, effects, HUD, billboards, ship damage */
    }
}

/* Everything, or what every race shares and the front end; in that order. */
std::vector<std::string> plan(const std::vector<std::string>& all, bool everything)
{
    std::vector<std::string> out{ kCatalogueBuiltin };
    for (const std::string& m : all)
        if (everything || hdfury_catalogue_group(m) == CatalogueGroup::Shared) out.push_back(m);
    if (everything) for (const std::string& m : all) { out.push_back(zone_tier(m)); out.push_back(m + kRareTag); }
    std::stable_sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return rank_of(a) < rank_of(b); });
    return out;
}

/* Models built together: of one tier, and a track's (its directory's), or up
 * to so many others. Larger is quicker (what the models share is described
 * once, the archives are read once); smaller loses less when a race stops it. */
constexpr size_t kBatch = 48;
std::string batch_key(const std::string& m)
{
    const std::string t = std::to_string(rank_of(m));
    return hdfury_catalogue_group(model_of(m)) == CatalogueGroup::Track ? t + m.substr(0, m.rfind('/')) : t;
}

/* ---- the worker ------------------------------------------------------------ */
void run()
{
    const std::vector<std::string> all = hdfury_catalogue_models(g_usrdir);
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    unsigned hold_total = 0, hold_done = 0;
    bool shown = false;
    for (;;) {
        /* 1. a loading race's models */
        std::vector<std::string> hold;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            while (!g_hold.empty()) {
                if (!is_done_locked(g_hold.front())) hold.push_back(g_hold.front());
                g_hold.pop_front();
            }
            if (hold.empty() && hold_total) { hold_total = hold_done = 0; }
            if (hold.empty() && !hdfury_racing()) { g_race.clear(); g_race_zone = false; }
        }
        if (!hold.empty()) {
            /* one tier at a time: the race's own first */
            std::set<std::string> want;
            for (const std::string& m : hold) if (!is_other_tier(m)) want.insert(m);
            if (want.empty()) want.insert(hold.begin(), hold.end());
            else {
                std::lock_guard<std::mutex> lk(g_mu);
                for (const std::string& m : hold) if (is_other_tier(m)) g_hold.push_back(m);
            }
            const Build b = build(want, hw > 2 ? hw - 1 : 1, hold_done, &hold_total, false, hdfury_demo_leaving);
            if (b.cancelled) {   /* a button, in a demo: the game leaves it once it has loaded, so no more of this */
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_hold.clear();
                }
                g_cv.notify_all();
                hold_total = hold_done = 0;
                report(0, 0, false);
                std::printf("[shaders] loading: stopped, the demo is being left\n");
                std::fflush(stdout);
                continue;
            }
            hold_done += b.described;
            report(hold_done, hold_total, false);
            shown = true;
            built(want);
            g_cv.notify_all();
            std::printf("[shaders] loading: %zu models, %u pipelines described in %.1f s, %u built in %.1f s\n",
                        want.size(), b.described, b.describe_s, b.built, b.build_s);
            std::fflush(stdout);
            continue;
        }

        /* 2. in the menus, the plan */
        std::set<std::string> next;
        std::string batch;
        unsigned planned = 0, planned_done = 0;
        if (!hdfury_racing()) {
            rsx_vkpl_device dev{};
            if (rsx_vk_build_device(&dev) == 0) {
                const std::vector<std::string> p = plan(all, hdfury::ui::Settings::get().shaders == 1);
                std::lock_guard<std::mutex> lk(g_mu);
                load_record_locked(dev);
                planned = (unsigned)p.size();
                for (const std::string& m : p) {
                    if (is_done_locked(m)) planned_done++;
                    else if (next.empty()) { next.insert(m); batch = batch_key(m); }
                    else if (next.size() < kBatch && batch_key(m) == batch) next.insert(m);
                }
            }
        }
        if (!next.empty()) {
            report(planned_done, planned, true);
            shown = true;
            const Build b = build(next, hw > 3 ? hw - 2 : 1, 0, nullptr, true, [] {
                if (hdfury_racing()) return true;
                std::lock_guard<std::mutex> lk(g_mu);
                return !g_hold.empty();
            });
            std::printf("[shaders] menus: %zu models (%s), %u pipelines described in %.1f s, %u built in %.1f s%s (%u of %u models)\n", next.size(),
                        next.begin()->c_str(), b.described, b.describe_s, b.built, b.build_s, b.cancelled ? ", stopped: a race" : "",
                        planned_done + (b.cancelled ? 0 : (unsigned)next.size()), planned);
            std::fflush(stdout);
            if (!b.cancelled) built(next);
            note_saved();
            continue;
        }

        /* 3. nothing to do */
        if (shown) { report(0, 0, true); shown = false; }
        note_saved();
        std::unique_lock<std::mutex> lk(g_mu);
        g_cv.wait_for(lk, std::chrono::milliseconds(500), [] { return !g_hold.empty(); });
    }
}

/* On the game's reading thread: a model is being loaded. Held only for a
 * race (the menus' loads are the plan's: nobody waits for them there). */
void on_model(const std::string& m)
{
    if (!hdfury_racing() || hdfury_demo_leaving()) return;
    rsx_vkpl_device dev{};
    if (rsx_vk_build_device(&dev) != 0) return;   /* no device yet (booting): nothing to build on */
    std::unique_lock<std::mutex> lk(g_mu);
    load_record_locked(dev);
    std::vector<std::string> need{ kCatalogueBuiltin, m };
    g_race.insert(m);
    if (hdfury_catalogue_zone_file(m) && !g_race_zone) {   /* a Zone event: what it has loaded so far, too */
        g_race_zone = true;
        std::printf("[shaders] a Zone event (%s)\n", m.c_str());
        std::fflush(stdout);
        for (const std::string& r : g_race) need.push_back(zone_tier(r));
    } else if (g_race_zone) need.push_back(zone_tier(m));
    need.erase(std::remove_if(need.begin(), need.end(), [](const std::string& n) { return is_done_locked(n); }), need.end());
    if (need.empty()) return;
    g_hold.insert(g_hold.end(), need.begin(), need.end());
    g_cv.notify_all();
    const auto until = Clock::now() + kHoldAtMost;
    while (Clock::now() < until && !hdfury_demo_leaving() &&
           !g_cv.wait_for(lk, std::chrono::milliseconds(50), [&] { return std::all_of(need.begin(), need.end(), [](const std::string& n) { return is_done_locked(n); }); })) {}
}
}  // namespace

void hdfury_shader_job_start(const std::string& usrdir, std::function<void(unsigned, unsigned, bool)> progress)
{
    if (const char* e = std::getenv("HDFURY_SHADER_JOB"); e && *e == '0') {
        hdfury_catalogue_watch(usrdir);   /* still: the renderer lets go of a track when another loads */
        return;
    }
    g_usrdir = usrdir;
    g_progress = std::move(progress);
    if (!hdfury_catalogue_watch(usrdir, on_model)) return;
    std::thread(run).detach();
}
