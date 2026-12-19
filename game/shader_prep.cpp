// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_prep.cpp -- preparing the shaders (shader_prep.h): every pipeline
 * on the lists built ahead of time into the pipeline cache, and the shaders
 * translated into the SPIR-V cache on the way (rsx_vk_pipeline_list.h).
 *
 * The lists: the one shipped with a release (recorded by playing through,
 * built into the executable; see docs/RELEASING.md), and the player's own
 * ($PS3RECOMP_PIPELINE_LIST, recorded as they play).
 */
#include "shader_prep.h"
#include "shader_catalogue.h"

#include "rsx_vk_pipeline_list.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef HDFURY_SHIPPED_PIPELINES
/* the release's list, embedded at build time (game/CMakeLists.txt) */
extern "C" const unsigned char hdfury_shipped_pipelines[];
extern "C" const size_t hdfury_shipped_pipelines_size;
#endif

namespace {

std::vector<unsigned char> read_file(const char* path)
{
    std::vector<unsigned char> d;
    if (!path || !*path) return d;
    if (FILE* f = std::fopen(path, "rb")) {
        unsigned char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
        std::fclose(f);
    }
    return d;
}

struct Inputs {
    std::vector<unsigned char> own;
    std::vector<uint8_t> catalogue;
    const void* lists[3] = {};
    size_t sizes[3] = {};
    int n = 0;
    explicit Inputs(bool with_catalogue)
    {
        /* every world pipeline the game's files describe (shader_catalogue.h) */
        if (const char* root = std::getenv("PS3_VFS_ROOT"); with_catalogue && root && *root) {
            ShaderCatalogueStats s;
            const auto t0 = std::chrono::steady_clock::now();
            const bool made = hdfury_shader_catalogue(std::string(root) + "/PS3_GAME/USRDIR", {}, &catalogue, &s, false);
            std::printf("[shaders] catalogue made in %.1f s\n",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
            if (made) {
                std::printf("[shaders] catalogue: %u models, %u material instances, %u translated (%u duplicates, %u not "
                            "translated, %u failed, %u techniques of other passes), %u pipelines\n",
                            s.models, s.instances, s.translated, s.duplicates, s.untranslated, s.failed, s.skipped, s.pipelines);
                if (!catalogue.empty()) { lists[n] = catalogue.data(); sizes[n++] = catalogue.size(); }
                if (const char* out = std::getenv("HDFURY_CATALOGUE_OUT"); out && *out)   /* diagnostic: the list itself */
                    if (FILE* f = std::fopen(out, "wb")) { std::fwrite(catalogue.data(), 1, catalogue.size(), f); std::fclose(f); }
            }
        }
#ifdef HDFURY_SHIPPED_PIPELINES
        lists[n] = hdfury_shipped_pipelines;
        sizes[n++] = hdfury_shipped_pipelines_size;
#endif
        own = read_file(std::getenv("PS3RECOMP_PIPELINE_LIST"));
        if (!own.empty()) { lists[n] = own.data(); sizes[n++] = own.size(); }
    }
};

}  // namespace

unsigned hdfury_shader_prep_count()
{
    Inputs in(false);
    return rsx_vkpl_count(in.lists, in.sizes, in.n);
}

bool hdfury_shader_prep_run(ShaderPrepProgress* progress, unsigned* built)
{
    Inputs in(true);
    rsx_vkpl_progress p{};
    if (progress) {
        p.report = [](void* user, unsigned done, unsigned total) {
            auto* sp = static_cast<ShaderPrepProgress*>(user);
            sp->total.store(total);
            sp->done.store(done);
        };
        p.user = progress;
        p.cancel = &progress->cancel;
        progress->total.store(rsx_vkpl_count(in.lists, in.sizes, in.n));
    }
    return rsx_vkpl_build(in.lists, in.sizes, in.n, std::getenv("PS3RECOMP_PIPELINE_CACHE"), &p, built) == 0;
}
