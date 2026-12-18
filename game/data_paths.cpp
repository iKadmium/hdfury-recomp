// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * data_paths.cpp -- where the game's files are (see data_paths.h).
 */
#include "data_paths.h"

#include <cstdlib>
#include <filesystem>
#include <string>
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

std::string hdfury_install_data_root()
{
    if (const char* e = getenv("HDFURY_DATA"); e && *e) return fs::path(e).generic_string();
    return user_data_dir().generic_string();
}

#ifdef _WIN32
#include <knownfolders.h>
#include <shlobj.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace {
std::string g_chosen_saves;   /* hdfury_choose_save_dir */

/* Each entry of `from` (a save directory, trophies/) copied into `to`,
 * recursively, unless `to` has one of that name already: a save is never
 * replaced, nor mixed with another version of itself. The number copied. */
unsigned copy_saves(const fs::path& from, const fs::path& to)
{
    std::error_code ec;
    unsigned n = 0;
    for (const auto& de : fs::directory_iterator(from, ec)) {
        std::error_code ec2;
        const fs::path dst = to / de.path().filename();
        if (fs::exists(dst, ec2)) continue;
        fs::copy(de.path(), dst, fs::copy_options::recursive | fs::copy_options::skip_existing, ec2);
        if (!ec2) n++;
    }
    return n;
}
}  // namespace

void hdfury_choose_save_dir(const std::string& chosen)
{
    /* A content:// address is Android's mirror folder, not a place to save in. */
    g_chosen_saves = chosen.rfind("content://", 0) == 0 ? std::string() : chosen;
}

std::string hdfury_save_dir()
{
    fs::path d;
    if (const char* e = getenv("HDFURY_SAVES"); e && *e) d = fs::path(e);
    else if (!g_chosen_saves.empty()) d = fs::path(g_chosen_saves);
#ifdef _WIN32
    if (d.empty()) {
        PWSTR p = nullptr;
        if (SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &p) == S_OK && p) d = fs::path(p) / "hdfury-recomp";
        if (p) CoTaskMemFree(p);
    }
    if (d.empty())
        if (const wchar_t* u = _wgetenv(L"USERPROFILE")) d = fs::path(u) / "Saved Games" / "hdfury-recomp";
#else
    if (d.empty())
        if (const fs::path u = user_data_dir(); !u.empty()) d = u / "saves";
#endif
    if (d.empty()) d = fs::path("gamedata");   /* nowhere better: the old place */
    std::error_code ec;
    fs::create_directories(d, ec);
    return d.generic_string();
}

void hdfury_use_save_dir(std::string* note, const std::string& previous)
{
    std::string n;
    const char* set = getenv("PS3_SAVEDATA_DIR");
    if (set && *set) {   /* the environment chose: nothing to do */
        if (note) *note = std::string("saves in ") + set + " ($PS3_SAVEDATA_DIR)";
        return;
    }
    const fs::path dir = fs::path(hdfury_save_dir());
#ifdef _WIN32
    _putenv_s("PS3_SAVEDATA_DIR", dir.generic_string().c_str());
    if (!getenv("PS3_GAMEDATA_ROOT")) _putenv_s("PS3_GAMEDATA_ROOT", dir.generic_string().c_str());
#else
    setenv("PS3_SAVEDATA_DIR", dir.generic_string().c_str(), 1);
    setenv("PS3_GAMEDATA_ROOT", dir.generic_string().c_str(), 0);
#endif
    n = "saves in " + dir.generic_string();
    /* the old place (a build before this one): ./gamedata in the working directory */
    std::error_code ec;
    bool has_saves = false;
    for (const auto& de : fs::directory_iterator(dir, ec))
        if (de.is_directory(ec) && de.path().filename() != "trophies") { has_saves = true; break; }
    const fs::path old_saves = fs::path("gamedata") / "dev_hdd0" / "home" / "00000001" / "savedata";
    const fs::path old_trophies = fs::path("gamedata") / "trophies";
    if (!has_saves && is_dir(old_saves) && fs::absolute(old_saves, ec) != fs::absolute(dir, ec)) {
        unsigned copied = 0;
        for (const auto& de : fs::directory_iterator(old_saves, ec)) {
            if (!de.is_directory(ec)) continue;
            fs::copy(de.path(), dir / de.path().filename(), fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
            if (!ec) copied++;
        }
        if (is_dir(old_trophies))
            fs::copy(old_trophies, dir / "trophies", fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        if (copied) n += " (" + std::to_string(copied) + " copied from " + fs::absolute(old_saves, ec).generic_string() + ")";
    }
    /* the folder the saves were in last time, when another one was chosen since */
    if (!previous.empty() && previous.rfind("content://", 0) != 0) {
        const fs::path prev(previous);
        if (is_dir(prev) && fs::weakly_canonical(prev, ec) != fs::weakly_canonical(dir, ec)) {
            const unsigned c = copy_saves(prev, dir);
            n += " (" + std::to_string(c) + " copied from " + prev.generic_string() + ", where they were before; left there too)";
        }
    }
    if (note) *note = n;
}
