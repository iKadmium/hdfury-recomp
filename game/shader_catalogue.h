// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_catalogue.h -- every world pipeline the game can build, found in
 * its own files and described as a pipeline list (shader_catalogue.cpp), for
 * building ahead of time (shader_prep.h). Run before the game's renderer has
 * started.
 */
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct ShaderCatalogueStats {
    unsigned models = 0, instances = 0, bad_files = 0;
    unsigned skipped = 0;        /* techniques of passes not catalogued */
    unsigned duplicates = 0, translated = 0, untranslated = 0, failed = 0;
    unsigned pipelines = 0;      /* distinct pipelines in the list */
};

/* usrdir: the disc's PS3_GAME/USRDIR (the data00.psarc...). *list: the
 * pipeline list's bytes. false: no archives there, or no renderer to
 * describe with. */
bool hdfury_shader_catalogue(const std::string& usrdir, std::vector<uint8_t>* list, ShaderCatalogueStats* stats);
