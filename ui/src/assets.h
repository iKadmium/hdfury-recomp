// SPDX-License-Identifier: GPL-3.0-or-later
/* The menus' documents, styles and fonts, built into the executable
 * (ui/assets, ui/cmake/EmbedAssets.cmake). */
#pragma once
#include <cstddef>

namespace hdfury::ui {
struct EmbeddedAsset {
    const char* path;          /* relative to ui/assets, '/' separated */
    const unsigned char* data;
    size_t size;
};
extern const EmbeddedAsset kAssets[];   /* ends with a null path */
}  // namespace hdfury::ui
