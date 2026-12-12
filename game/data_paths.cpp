// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * data_paths.cpp -- where the game's files are (see data_paths.h).
 */
#include "data_paths.h"

#include <cstdlib>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
constexpr const char* kTitle = "BCES00664";

bool is_file(const fs::path& p) { std::error_code ec; return fs::is_regular_file(p, ec); }
bool is_dir(const fs::path& p) { std::error_code ec; return fs::is_directory(p, ec); }

/* The directory holding this executable, or empty. */
fs::path exe_dir()
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof buf[0]));
    if (n == 0 || n >= sizeof buf / sizeof buf[0]) return {};
    return fs::path(std::wstring(buf, n)).parent_path();
#else
    std::error_code ec;
    const fs::path p = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::path() : p.parent_path();
#endif
}

/* The platform's per-user data directory for this port, or empty. */
fs::path user_data_dir()
{
#ifdef _WIN32
    if (const wchar_t* b = _wgetenv(L"LOCALAPPDATA")) return fs::path(b) / "hdfury-recomp";
#else
    if (const char* b = getenv("XDG_DATA_HOME"); b && *b) return fs::path(b) / "hdfury-recomp";
    if (const char* h = getenv("HOME"); h && *h) return fs::path(h) / ".local" / "share" / "hdfury-recomp";
#endif
    return {};
}
}  // namespace

bool hdfury_game_data_at(const std::string& root, GameData* out, std::string* missing)
{
    const fs::path r(root);
    const fs::path elf = r / "elf" / "EBOOT.elf", disc = r / "extracted" / "disc", hdd0 = r / "hdd0";
    std::string m;
    if (!is_dir(r)) m = "no such directory";
    else {
        if (!is_file(elf)) m += " elf/EBOOT.elf";
        if (!is_dir(disc / "PS3_GAME")) m += " extracted/disc/PS3_GAME";
        if (!is_dir(hdd0 / "game" / kTitle)) m += std::string(" hdd0/game/") + kTitle;
        if (!m.empty()) m = "missing" + m;
    }
    if (missing) *missing = m;
    if (!m.empty()) return false;
    if (out) { out->root = r.generic_string(); out->elf = elf.generic_string(); out->disc = disc.generic_string(); out->hdd0 = hdd0.generic_string(); }
    return true;
}

bool hdfury_find_game_data(GameData* out, std::string* report)
{
    std::vector<std::pair<std::string, fs::path>> places;
    if (const char* e = getenv("HDFURY_DATA"); e && *e) places.push_back({ "$HDFURY_DATA", fs::path(e) });
    if (const char* a = getenv("APPIMAGE"); a && *a) places.push_back({ "next to the AppImage", fs::path(a).parent_path() / "data" });
    else if (const fs::path d = exe_dir(); !d.empty()) places.push_back({ "next to the executable", d / "data" });
    if (const fs::path u = user_data_dir(); !u.empty()) places.push_back({ "the user data directory", u });
    std::string rep;
    for (const auto& [what, p] : places) {
        std::string missing;
        if (hdfury_game_data_at(p.generic_string(), out, &missing)) {
            if (report) *report = "using " + p.generic_string() + " (" + what + ")";
            return true;
        }
        rep += "  " + p.generic_string() + " (" + what + "): " + missing + "\n";
    }
    if (report) *report = rep;
    return false;
}
