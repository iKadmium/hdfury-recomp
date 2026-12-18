// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_catalogue.h -- every world pipeline the game can build, found in
 * its own files and described as a pipeline list (shader_catalogue.cpp), for
 * building ahead of time (shader_prep.h).
 */
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct ShaderCatalogueStats {
    unsigned models = 0, instances = 0, bad_files = 0;
    unsigned skipped = 0;        /* techniques of passes not catalogued */
    unsigned duplicates = 0, translated = 0, untranslated = 0, failed = 0;
    unsigned pipelines = 0;      /* distinct pipelines in the list */
    double translate_s = 0, describe_s = 0, files_s = 0;   /* where the time went */
};

/* Which models go with what: a track's (data/environments/<track>/), a
 * ship's (data/ships/<ship>/, its liveries included), or shared by every
 * race (the front end, HUD, weapons, effects, ship damage...). */
/* Changes whenever the pipelines the catalogue describes would: what was
 * built with an older one is built again (shader_job.cpp). */
constexpr unsigned kCatalogueVersion = 1;

enum class CatalogueGroup { Shared, Track, Ship };
CatalogueGroup hdfury_catalogue_group(const std::string& model);

/* usrdir: the disc's PS3_GAME/USRDIR (the data00.psarc...). want: which
 * models (archive names, e.g. "data/hud/hud.rcsmodel"; empty: all). *list:
 * the pipeline list's bytes. live: the game is running (its device decides
 * the state that depends on device features); else none is yet. false: no
 * archives there, or no renderer to describe with. One at a time. */
bool hdfury_shader_catalogue(const std::string& usrdir, const std::function<bool(const std::string&)>& want,
                             std::vector<uint8_t>* list, ShaderCatalogueStats* stats, bool live);

/* What the game loads: from now on, every model it reads out of the
 * archives (each once). hook: called with each, on the thread reading it,
 * before the read returns (it may hold the game there). _loaded_models:
 * those read since the last call. */
bool hdfury_catalogue_watch(const std::string& usrdir, std::function<void(const std::string&)> hook = {});
std::vector<std::string> hdfury_catalogue_loaded_models();

/* Every model in the archives (sorted). */
std::vector<std::string> hdfury_catalogue_models(const std::string& usrdir);
