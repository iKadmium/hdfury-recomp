// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * folder_pick.h -- the system's folder picker (the save folder, Settings):
 * SDL's on the desktop; on Android the activity's own (SDL has none there),
 * which answers with a content:// folder the app keeps permission for. One
 * pick at a time; the answer is polled.
 *
 * On Android also the way into such a folder (android_tree), for the save
 * mirror (game/android_saves.cpp): any thread.
 */
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <string>
#include <vector>

namespace hdfury::ui {

void pick_folder(SDL_Window* window);
/* True once the picker has answered: *path is the folder, empty when the
 * player backed out or there was no picker (*error says which). */
bool take_picked_folder(std::string* path, std::string* error);

#ifdef __ANDROID__
namespace android_tree {
struct File { std::string path; uint64_t size = 0; int64_t modified_ms = 0; };
bool usable(const std::string& tree);   /* the permission is still held */
std::string name(const std::string& tree);   /* Documents/WipEout HD */
bool list(const std::string& tree, std::vector<File>* out);   /* every file, '/'-relative */
/* "r" or "w" (made with its directories when missing, emptied); a
 * descriptor the caller closes, or -1 */
int open(const std::string& tree, const std::string& path, const char* mode);
}  // namespace android_tree
#endif

}  // namespace hdfury::ui
