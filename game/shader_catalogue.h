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
constexpr unsigned kCatalogueVersion = 5;

enum class CatalogueGroup { Shared, Track, Ship };
CatalogueGroup hdfury_catalogue_group(const std::string& model);

/* Which of a material's passes. Zone events have their own (ZoneMode,
 * ZoneTrans: over half of all pipelines), and no other event draws them.
 * They are lit simply, so of those Zone is the ones seen drawn (Ambient, no
 * spot lights, no shadow map: about a quarter), ZoneRest the others. */
enum class CataloguePasses { All, Race, Zone, ZoneRest };

/* usrdir: the disc's PS3_GAME/USRDIR (the data00.psarc...). want: which
 * models (archive names, e.g. "data/hud/hud.rcsmodel"; empty: all). *list:
 * the pipeline list's bytes. live: the game is running (its device decides
 * the state that depends on device features); else none is yet. cancel:
 * polled; true stops it, and the list holds what was described. false: no
 * archives there, or no renderer to describe with. One at a time. */
bool hdfury_shader_catalogue(const std::string& usrdir, const std::function<bool(const std::string&)>& want,
                             std::vector<uint8_t>* list, ShaderCatalogueStats* stats, bool live,
                             CataloguePasses passes = CataloguePasses::All, const std::function<bool()>& cancel = {});

/* As a model: the draws that belong to none, of the executable's own effects
 * (HUD, particles, sky, post chain) and of the port's own shaders. Described
 * only live (the game's image is in memory then). */
extern const char* const kCatalogueBuiltin;

/* A model only a Zone event loads (its ships, its arenas). */
bool hdfury_catalogue_zone_file(const std::string& name);

/* What the game loads: from now on, every model it reads out of the
 * archives. hook: called with each read of one, on the thread reading it,
 * before the read returns (it may hold the game there). _loaded_models: those first read since the last call. */
bool hdfury_catalogue_watch(const std::string& usrdir, std::function<void(const std::string&)> hook = {});
std::vector<std::string> hdfury_catalogue_loaded_models();

/* Every model in the archives (sorted). */
std::vector<std::string> hdfury_catalogue_models(const std::string& usrdir);
