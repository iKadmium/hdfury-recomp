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

#include "rsx_vk_pipeline_list.h"

#include <cstdio>
#include <cstdlib>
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
    const void* lists[2] = {};
    size_t sizes[2] = {};
    int n = 0;
    Inputs()
    {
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
    Inputs in;
    return rsx_vkpl_count(in.lists, in.sizes, in.n);
}

bool hdfury_shader_prep_run(ShaderPrepProgress* progress, unsigned* built)
{
    Inputs in;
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
