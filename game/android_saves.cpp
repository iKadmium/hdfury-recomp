// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * android_saves.cpp -- the save mirror on Android (docs/MENUS.md, "Saves").
 *
 * The game saves into its own storage (data_paths.h). When the player has
 * chosen a folder in shared storage (Settings, Saves: the system's folder
 * picker, a content:// folder the app keeps permission for), the saves are
 * mirrored there, so a sync tool (Syncthing) can reach them:
 *   - at start, before the game reads a save: what changed in the folder, or
 *     is not here, is read in; what is not in the folder is written out;
 *   - while the game runs: what changed here is written out (checked every
 *     few seconds, and at once when the app leaves the screen); nothing is
 *     read in under a running game;
 *   - a save that changed on both sides: the newer one wins;
 *   - nothing is deleted, here or there.
 * What each file was at the last sync (its size and time here, its time
 * there) is kept in save-mirror.txt beside settings.ini, which is how a
 * change is told from a copy the mirror made itself.
 */
#ifdef __ANDROID__
#include "hdfury/ui/folder_pick.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace tree = hdfury::ui::android_tree;

namespace {

struct Seen { uint64_t size = 0; int64_t mtime_ns = 0; int64_t tree_ms = 0; };
struct Local { uint64_t size = 0; int64_t mtime_ns = 0; };

std::mutex g_m;               /* the state below and every sync */
std::condition_variable g_cv;
fs::path g_local, g_state_file;
std::string g_tree;           /* empty: no folder chosen */
std::map<std::string, Seen> g_seen;
std::map<std::string, Local> g_last_scan;   /* here, at the last pass */
bool g_flush = false, g_started = false;

int64_t mtime_ns(const struct stat& st) { return (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec; }

std::map<std::string, Local> scan_local()
{
    std::map<std::string, Local> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(g_local, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        struct stat st {};
        if (stat(it->path().c_str(), &st) != 0) continue;
        out[fs::relative(it->path(), g_local, ec).generic_string()] = { (uint64_t)st.st_size, mtime_ns(st) };
    }
    return out;
}

void load_state()
{
    g_seen.clear();
    std::ifstream in(g_state_file);
    std::string line;
    if (!std::getline(in, line) || line != g_tree) return;   /* another folder: start afresh */
    while (std::getline(in, line)) {
        std::istringstream s(line);
        std::string rel;
        Seen v;
        if (std::getline(s, rel, '\t') && (s >> v.size >> v.mtime_ns >> v.tree_ms)) g_seen[rel] = v;
    }
}

void save_state()
{
    const fs::path tmp = fs::path(g_state_file).concat(".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << g_tree << "\n";
        for (const auto& [rel, v] : g_seen) out << rel << "\t" << v.size << "\t" << v.mtime_ns << "\t" << v.tree_ms << "\n";
        if (!out) return;
    }
    std::error_code ec;
    fs::rename(tmp, g_state_file, ec);
}

bool copy_fd(int from, int to)
{
    char buf[65536];
    for (;;) {
        const ssize_t n = read(from, buf, sizeof buf);
        if (n == 0) return true;
        if (n < 0) return false;
        for (ssize_t off = 0; off < n;) {
            const ssize_t w = write(to, buf + off, (size_t)(n - off));
            if (w <= 0) return false;
            off += w;
        }
    }
}

bool push(const std::string& rel)
{
    const int in = open((g_local / rel).c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    const int out = tree::open(g_tree, rel, "w");
    const bool ok = out >= 0 && copy_fd(in, out);
    close(in);
    if (out >= 0) close(out);
    return ok;
}

bool pull(const std::string& rel)
{
    const int in = tree::open(g_tree, rel, "r");
    if (in < 0) return false;
    const fs::path dst = g_local / rel, part = fs::path(dst).concat(".mirror-part");
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    const int out = open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    bool ok = out >= 0 && copy_fd(in, out);
    close(in);
    if (out >= 0) {
        fsync(out);
        ok = close(out) == 0 && ok;
    }
    if (ok) fs::rename(part, dst, ec);
    else fs::remove(part, ec);
    return ok && !ec;
}

/* One pass; `reading`: may read in from the folder (at start only). With
 * `only_if_changed`, the folder is looked at only when something here
 * changed since the last pass. */
void sync_locked(bool reading, bool only_if_changed)
{
    if (g_tree.empty() || g_local.empty()) return;
    const std::map<std::string, Local> here = scan_local();
    if (only_if_changed) {
        bool changed = here.size() != g_last_scan.size();
        for (auto a = here.cbegin(), b = g_last_scan.cbegin(); !changed && a != here.end(); ++a, ++b)
            changed = a->first != b->first || a->second.size != b->second.size || a->second.mtime_ns != b->second.mtime_ns;
        if (!changed) return;
    }
    g_last_scan = here;
    if (!tree::usable(g_tree)) {
        std::fprintf(stderr, "[saves] the save folder is not reachable any more (choose it again in Settings)\n");
        return;
    }
    std::vector<tree::File> list;
    if (!tree::list(g_tree, &list)) return;
    std::map<std::string, tree::File> there;
    for (const tree::File& f : list) there[f.path] = f;

    std::vector<std::string> pushed;
    int n_push = 0, n_pull = 0;
    std::map<std::string, bool> all;
    for (const auto& [rel, l] : here) all[rel] = true;
    for (const auto& [rel, f] : there) all[rel] = true;
    for (const auto& [rel, unused] : all) {
        (void)unused;
        if (rel.size() > 12 && rel.compare(rel.size() - 12, 12, ".mirror-part") == 0) continue;
        const auto h = here.find(rel);
        const auto t = there.find(rel);
        const auto s = g_seen.find(rel);
        const bool have_here = h != here.end(), have_there = t != there.end();
        const bool here_changed = have_here && (s == g_seen.end() || s->second.size != h->second.size || s->second.mtime_ns != h->second.mtime_ns);
        const bool there_changed = have_there && (s == g_seen.end() || s->second.tree_ms != t->second.modified_ms);
        bool do_push = false, do_pull = false;
        if (have_here && !have_there) do_push = true;
        else if (!have_here && have_there) do_pull = reading;
        else if (here_changed && !there_changed) do_push = true;
        else if (there_changed && !here_changed) do_pull = reading;
        else if (here_changed && there_changed) {   /* both: the newer one */
            if (t->second.modified_ms > h->second.mtime_ns / 1000000) do_pull = reading;
            else do_push = true;
        }
        if (do_push && push(rel)) { pushed.push_back(rel); n_push++; }
        if (do_pull && pull(rel)) {
            n_pull++;
            struct stat st {};
            if (stat((g_local / rel).c_str(), &st) == 0) {
                g_seen[rel] = { (uint64_t)st.st_size, mtime_ns(st), t->second.modified_ms };
                g_last_scan[rel] = { (uint64_t)st.st_size, mtime_ns(st) };
            }
        }
    }
    /* what was written out: its time there, as the folder now says */
    if (!pushed.empty() && tree::list(g_tree, &list)) {
        there.clear();
        for (const tree::File& f : list) there[f.path] = f;
        for (const std::string& rel : pushed) {
            const auto h = here.find(rel);
            const auto t = there.find(rel);
            if (h != here.end() && t != there.end()) g_seen[rel] = { h->second.size, h->second.mtime_ns, t->second.modified_ms };
        }
    }
    if (n_push || n_pull) {
        std::fprintf(stderr, "[saves] mirror (%s): %d written out, %d read in\n", tree::name(g_tree).c_str(), n_push, n_pull);
        save_state();
    }
}

void mirror_thread()
{
    std::unique_lock<std::mutex> l(g_m);
    for (;;) {
        g_cv.wait_for(l, std::chrono::seconds(5), [] { return g_flush; });
        const bool forced = g_flush;
        g_flush = false;
        sync_locked(false, !forced);
    }
}

}  // namespace

/* At boot, before the game reads a save: read in what changed in the chosen
 * folder (none chosen: nothing), then mirror from then on. */
void hdfury_android_saves_start(const std::string& local_dir, const std::string& chosen)
{
    std::lock_guard<std::mutex> l(g_m);
    g_local = local_dir;
    if (const char* c = std::getenv("XDG_CONFIG_HOME"); c && *c) g_state_file = fs::path(c) / "hdfury-recomp" / "save-mirror.txt";
    else g_state_file = fs::path(local_dir) / ".." / "save-mirror.txt";
    std::error_code ec;
    fs::create_directories(g_state_file.parent_path(), ec);
    g_tree = chosen.rfind("content://", 0) == 0 ? chosen : std::string();
    load_state();
    if (!g_tree.empty()) {
        std::fprintf(stderr, "[saves] mirroring to %s\n", tree::name(g_tree).c_str());
        sync_locked(true, false);
    }
    if (!g_started) {
        g_started = true;
        std::thread(mirror_thread).detach();
    }
}

/* A folder chosen while the game runs (Settings): mirrored to from now on.
 * What is in it is not read in until the next start. */
void hdfury_android_saves_folder(const std::string& chosen)
{
    {
        std::lock_guard<std::mutex> l(g_m);
        const std::string t = chosen.rfind("content://", 0) == 0 ? chosen : std::string();
        if (t == g_tree) return;
        g_tree = t;
        load_state();
        g_flush = true;
    }
    g_cv.notify_one();
}

/* The app is leaving the screen: write out what changed, now. */
void hdfury_android_saves_flush()
{
    {
        std::lock_guard<std::mutex> l(g_m);
        g_flush = true;
    }
    g_cv.notify_one();
}
#endif /* __ANDROID__ */
