// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/ui/settings.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace hdfury::ui {

namespace {

std::atomic<uint64_t> g_generation{1};

fs::path config_dir()   /* HDFURY_CONFIG_DIR overrides (tests) */
{
    if (const char* d = getenv("HDFURY_CONFIG_DIR"); d && *d) return fs::path(d);
#ifdef _WIN32
    if (const wchar_t* a = _wgetenv(L"APPDATA"); a && *a) return fs::path(a) / "hdfury-recomp";
#else
    if (const char* x = getenv("XDG_CONFIG_HOME"); x && *x) return fs::path(x) / "hdfury-recomp";
    if (const char* h = getenv("HOME"); h && *h) return fs::path(h) / ".config" / "hdfury-recomp";
#endif
    return fs::path("config");
}

bool parse_bool(const std::string& v, bool* out)
{
    if (v == "1" || v == "true" || v == "on") { *out = true; return true; }
    if (v == "0" || v == "false" || v == "off") { *out = false; return true; }
    return false;
}

bool parse_int(const std::string& v, int lo, int hi, int* out)
{
    char* end = nullptr;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (v.empty() || *end || n < lo || n > hi) return false;
    *out = (int)n;
    return true;
}

void set_env_default(const char* name, const char* value)
{
    if (const char* e = getenv(name); e && *e) return;   /* the environment wins */
#ifdef _WIN32
    _putenv_s(name, value);   /* the C runtime's copy, which the game's getenv reads */
#else
    setenv(name, value, 1);
#endif
}

}  // namespace

Settings& Settings::get()
{
    static Settings s;
    return s;
}

std::string Settings::path() { return (config_dir() / "settings.ini").generic_string(); }

uint64_t Settings::generation() const { return g_generation.load(); }

void Settings::load(std::string* note)
{
    const fs::path p = config_dir() / "settings.ini";
    std::ifstream in(p);
    if (!in) {
        if (note) *note = "settings: defaults (no " + p.generic_string() + ")";
        return;
    }
    Settings s;   /* defaults, filled from the file */
    std::string line;
    int bad = 0, n = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { bad++; continue; }
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        bool ok = true;
        if (k == "resolution") ok = parse_int(v, 0, 4, &s.resolution);
        else if (k == "aspect") ok = parse_int(v, 0, 3, &s.aspect);
        else if (k == "fullscreen") ok = parse_bool(v, &s.fullscreen);
        else if (k == "edge_smoothing") ok = parse_bool(v, &s.edge_smoothing);
        else if (k == "vibration") ok = parse_bool(v, &s.vibration);
        else if (k == "show_fps") ok = parse_bool(v, &s.show_fps);
        else if (k == "frame_limit") ok = parse_int(v, 0, 1, &s.frame_limit);
        else if (k == "prompts") ok = parse_int(v, 0, 3, &s.prompts);
        else if (k == "swap_confirm") ok = parse_bool(v, &s.swap_confirm);
        else if (k == "volume") ok = parse_int(v, 0, 100, &s.volume);
        else if (k == "skip_intro") ok = parse_bool(v, &s.skip_intro);
        else if (k == "start_in") ok = parse_int(v, 0, 1, &s.start_in);
        else if (k == "shaders") ok = parse_int(v, 0, 1, &s.shaders);
        else if (k == "save_dir") s.save_dir = v;
        else if (k == "save_dir_used") s.save_dir_used = v;
        /* an unknown key (a newer build's) is left alone */
        if (!ok) bad++; else n++;
    }
    in.close();
    if (bad) {
        /* Not ours to guess at: set aside, defaults used, a note in the log. */
        std::error_code ec;
        fs::rename(p, fs::path(p).concat(".bad"), ec);
        if (note) *note = "settings: " + p.generic_string() + " had " + std::to_string(bad) + " unreadable line(s); set aside as settings.ini.bad, defaults used";
        return;
    }
#ifdef __ANDROID__
    s.fullscreen = true;   /* always (settings.h): a saved 0 would bring the system bars back */
#endif
    *this = s;
    if (note) *note = "settings: " + p.generic_string() + " (" + std::to_string(n) + " values)";
}

void Settings::save() const
{
    std::error_code ec;
    fs::create_directories(config_dir(), ec);
    const fs::path p = config_dir() / "settings.ini";
    std::ostringstream o;
    o << "# hdfury-recomp settings (the Settings menu writes this file)\n"
      << "resolution=" << resolution << "\n"
      << "aspect=" << aspect << "\n"
      << "fullscreen=" << (fullscreen ? 1 : 0) << "\n"
      << "edge_smoothing=" << (edge_smoothing ? 1 : 0) << "\n"
      << "vibration=" << (vibration ? 1 : 0) << "\n"
      << "prompts=" << prompts << "\n"
      << "swap_confirm=" << (swap_confirm ? 1 : 0) << "\n"
      << "volume=" << volume << "\n"
      << "skip_intro=" << (skip_intro ? 1 : 0) << "\n"
      << "start_in=" << start_in << "\n"
      << "shaders=" << shaders << "\n"
      << "show_fps=" << (show_fps ? 1 : 0) << "\n"
      << "frame_limit=" << frame_limit << "\n"
      << "save_dir=" << save_dir << "\n"
      << "save_dir_used=" << save_dir_used << "\n";
    /* Written beside, then moved over: a crash mid-write leaves the old file. */
    const fs::path tmp = fs::path(p).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << o.str();
        if (!out) return;
    }
    fs::rename(tmp, p, ec);
    if (ec) { fs::remove(p, ec); fs::rename(tmp, p, ec); }
}

void Settings::changed()
{
    save();
    g_generation.fetch_add(1);
}

void Settings::apply_at_start() const
{
    static const char* const lines[] = {"1080", "720", "1440", "2160", "display"};
    static const char* const shapes[] = {"16:9", "16:10", "21:9", "display"};
    set_env_default("HDFURY_RESOLUTION", lines[resolution >= 0 && resolution <= 4 ? resolution : 0]);
    set_env_default("HDFURY_ASPECT", shapes[aspect >= 0 && aspect <= 3 ? aspect : 0]);
    set_env_default("HDFURY_AA", edge_smoothing ? "1" : "0");
    set_env_default("HDFURY_REFRESH", frame_limit == 1 ? "display" : "60");
    set_env_default("HDFURY_SKIP_INTRO", skip_intro ? "1" : "0");
    set_env_default("HDFURY_LAUNCHER", start_in == 1 ? "0" : "1");
    set_env_default("PS3RECOMP_FULLSCREEN", fullscreen ? "1" : "0");
}

}  // namespace hdfury::ui
