// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The game's official updates, from Sony's update server: the list (an XML
 * document over HTTPS, https://a0.ww.np.dl.playstation.net/tpl/np/<title>/
 * <title>-ver.xml) and the packages it names (plain HTTP), each checked
 * against the size and SHA-1 the list gives.
 */
#pragma once
#include <filesystem>
#include <string>
#include <vector>

#include "hdfury/setup/http.h"

namespace hdfury::setup {

struct UpdatePackage {
    std::string version, url, sha1;   /* sha1: lower-case hex */
    uint64_t size = 0;
    std::string file_name() const;    /* the URL's last part */
};

/* The list for title (default: this port's). Throws Error. */
std::vector<UpdatePackage> fetch_update_list(Http& http, Progress& progress, const std::string& title = "");

/* The packages the list names, into dir (made if missing): a file already
 * there with the right size and SHA-1 is kept, anything else downloaded to
 * <name>.part, checked, then renamed. The paths, in version order. */
std::vector<std::filesystem::path> download_updates(Http& http, const std::filesystem::path& dir, Progress& progress);

/* One package from the list, the same way (kept if already right). */
std::filesystem::path download_update(Http& http, const UpdatePackage& package, const std::filesystem::path& dir, Progress& progress);

/* A package's SHA-1 as the update list gives it (lower-case hex): of all
 * but its last 32 bytes, which hold the same digest (checked too). Empty if
 * the file cannot be read or its own digest disagrees. */
std::string package_sha1(const std::filesystem::path& path);

}  // namespace hdfury::setup
