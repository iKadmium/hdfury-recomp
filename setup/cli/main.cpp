// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hdfury-setup: the command-line front end of the setup library (setup/).
 *
 *   hdfury-setup install --iso <disc.iso> --updates <dir | pkg...> [--out <data root>]
 *   hdfury-setup iso-ls <disc.iso>
 *   hdfury-setup pkg-ls <update.pkg>
 *   hdfury-setup updates [--dir <dir>]
 *   hdfury-setup eboot [--out <EBOOT.elf>] [--dir <dir> | --pkg <02.51 pkg>]   (the executable alone, for builds)
 *
 * --out defaults to the per-user data directory the game looks in
 * (%LOCALAPPDATA%\hdfury-recomp; $XDG_DATA_HOME/hdfury-recomp, by default
 * ~/.local/share/hdfury-recomp).
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "hdfury/setup/install.h"
#include "hdfury/setup/iso9660.h"
#include "hdfury/setup/pkg.h"
#include "hdfury/setup/self.h"
#include "hdfury/setup/updates.h"

namespace fs = std::filesystem;
using namespace hdfury::setup;

namespace {

fs::path default_data_root()
{
#ifdef _WIN32
    if (const wchar_t* b = _wgetenv(L"LOCALAPPDATA")) return fs::path(b) / "hdfury-recomp";
#else
    if (const char* b = getenv("XDG_DATA_HOME"); b && *b) return fs::path(b) / "hdfury-recomp";
    if (const char* h = getenv("HOME"); h && *h) return fs::path(h) / ".local" / "share" / "hdfury-recomp";
#endif
    return {};
}

/* One line a stage, its percentage updated in place. */
class TermProgress final : public Progress {
public:
    void stage(const std::string& what, uint64_t total) override
    {
        end_line();
        what_ = what; total_ = total; done_ = 0; shown_ = -1;
        std::printf("%s...", what.c_str());
        std::fflush(stdout);
        open_ = true;
    }
    void advance(uint64_t delta) override
    {
        done_ += delta;
        if (!total_) return;
        const int pct = (int)(done_ * 100 / total_);
        if (pct == shown_) return;
        shown_ = pct;
        std::printf("\r%s... %3d%%", what_.c_str(), pct);
        std::fflush(stdout);
    }
    void end_line() { if (open_) std::printf("\n"); open_ = false; }

private:
    std::string what_;
    uint64_t total_ = 0, done_ = 0;
    int shown_ = -1;
    bool open_ = false;
};

int usage()
{
    std::printf("usage:\n"
                "  hdfury-setup install --iso <disc.iso> (--download | --updates <dir | pkg...>) [--out <data root>]\n"
                "  hdfury-setup updates [--dir <dir>]     download the four updates from Sony (or check them)\n"
                "  hdfury-setup eboot [--out <EBOOT.elf>] [--dir <dir> | --pkg <02.51 update.pkg>]\n"
                "                                         the game's executable alone, from Sony's 02.51 update\n"
                "                                         (what a build needs; no disc). --pkg: a package you\n"
                "                                         already have, no network\n"
                "  hdfury-setup iso-ls <disc.iso>\n"
                "  hdfury-setup pkg-ls <update.pkg>\n"
                "  hdfury-setup self <EBOOT.BIN> <EBOOT.elf>\n"
                "The disc image is your own WipEout HD Fury (Europe, %s), decrypted. The updates\n"
                "are the game's four official packages (02.10, 02.30, 02.50, 02.51).\n"
                "--out defaults to %s\n", kTitleId, default_data_root().string().c_str());
    return 2;
}

int cmd_install(int argc, char** argv)
{
    InstallOptions opt;
    bool download = false;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--iso" && i + 1 < argc) opt.iso = argv[++i];
        else if (a == "--out" && i + 1 < argc) opt.data_root = argv[++i];
        else if (a == "--download") download = true;
        else if (a == "--updates") {
            while (i + 1 < argc && argv[i + 1][0] != '-') {
                const fs::path p = argv[++i];
                std::error_code ec;
                if (fs::is_directory(p, ec)) {
                    for (const auto& de : fs::directory_iterator(p, ec))
                        if (de.path().extension() == ".pkg" || de.path().extension() == ".PKG") opt.updates.push_back(de.path());
                } else {
                    opt.updates.push_back(p);
                }
            }
        } else return usage();
    }
    if (opt.iso.empty() || (opt.updates.empty() && !download)) return usage();
    if (opt.data_root.empty()) opt.data_root = default_data_root();
    std::printf("Setting up WipEout HD Fury in %s\n", opt.data_root.string().c_str());
    if (download && opt.updates.empty()) {   /* kept next to the data, so a second run reuses them */
        TermProgress dp;
        const auto http = make_http();
        opt.updates = download_updates(*http, opt.data_root / "updates", dp);
        dp.end_line();
    }
    TermProgress tp;
    const InstallReport rep = install(opt, tp);
    tp.end_line();
    std::printf("Disc %s %s: %llu files, %.1f GB. Updates installed up to %s (%llu files).\n", rep.disc_title.c_str(),
                rep.disc_version.c_str(), (unsigned long long)rep.disc_files, rep.disc_bytes / 1e9, rep.installed_version.c_str(),
                (unsigned long long)rep.update_files);
    if (rep.eboot_written) std::printf("The game's executable is in place (elf/EBOOT.elf). Done.\n");
    return 0;
}

int cmd_updates(int argc, char** argv)
{
    fs::path dir = default_data_root() / "updates";
    for (int i = 2; i < argc; i++) {
        if (std::string(argv[i]) == "--dir" && i + 1 < argc) dir = argv[++i];
        else return usage();
    }
    const auto http = make_http();
    TermProgress tp;
    const auto list = fetch_update_list(*http, tp);
    tp.end_line();
    for (const UpdatePackage& p : list)
        std::printf("  %s  %10llu bytes  sha1 %s  %s\n", p.version.c_str(), (unsigned long long)p.size, p.sha1.c_str(), p.url.c_str());
    const auto paths = download_updates(*http, dir, tp);
    tp.end_line();
    for (const auto& p : paths) std::printf("ok  %s\n", p.string().c_str());
    return 0;
}

/* The game's executable alone, from Sony's 02.51 update: what the build
 * needs (CI makes the game this way, with no disc). With --pkg, from a
 * package already on disk (no network); otherwise downloaded into --dir
 * (or reused from there). */
int cmd_eboot(int argc, char** argv)
{
    fs::path out = default_data_root() / "elf" / "EBOOT.elf";
    fs::path dir = default_data_root() / "updates";
    fs::path pkg;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == "--pkg" && i + 1 < argc) pkg = argv[++i];
        else return usage();
    }
    if (pkg.empty()) {
        const auto http = make_http();
        TermProgress tp;
        const auto list = fetch_update_list(*http, tp);
        tp.end_line();
        const auto it = std::find_if(list.begin(), list.end(), [](const UpdatePackage& p) { return p.version == "02.51"; });
        if (it == list.end()) throw Error("Sony's update list has no 02.51 for this game");
        pkg = download_update(*http, *it, dir, tp);
        tp.end_line();
    }
    extract_eboot(pkg, out);
    std::printf("%s: the 02.51 executable, decrypted and checked (sha256 %s)\n", out.string().c_str(), kEbootSha256);
    return 0;
}

int cmd_iso_ls(const char* path)
{
    const auto src = open_file(path);
    const Iso9660 iso(*src);
    std::printf("%s names\n", iso.joliet() ? "Joliet" : "ISO 9660");
    for (const IsoEntry& e : iso.entries())
        std::printf("%12llu  %s%s\n", (unsigned long long)e.size, e.path.c_str(), e.dir ? "/" : "");
    return 0;
}

int cmd_self(const char* in, const char* out)
{
    const auto src = open_file(in);
    std::vector<uint8_t> self((size_t)src->size());
    src->read(0, self.data(), self.size());
    const std::vector<uint8_t> elf = decrypt_self(self);
    write_file(out, elf.data(), elf.size());
    std::printf("%s: %zu bytes, sha256 %s%s\n", out, elf.size(), sha256_hex(elf).c_str(),
                sha256_hex(elf) == kEbootSha256 ? " (the 02.51 executable this port is built from)" : "");
    return 0;
}

int cmd_pkg_ls(const char* path)
{
    const auto src = open_file(path);
    const Pkg pkg(*src);
    std::printf("%s (title %s)\n", pkg.content_id().c_str(), pkg.title_id().c_str());
    for (const PkgItem& it : pkg.items())
        std::printf("%12llu  %08X  %s%s\n", (unsigned long long)it.size, it.flags, it.path.c_str(), it.dir ? "/" : "");
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    try {
        if (cmd == "install") return cmd_install(argc, argv);
        if (cmd == "updates") return cmd_updates(argc, argv);
        if (cmd == "eboot") return cmd_eboot(argc, argv);
        if (cmd == "iso-ls" && argc == 3) return cmd_iso_ls(argv[2]);
        if (cmd == "pkg-ls" && argc == 3) return cmd_pkg_ls(argv[2]);
        if (cmd == "self" && argc == 4) return cmd_self(argv[2], argv[3]);
    } catch (const Error& e) {
        std::fprintf(stderr, "\nerror: %s\n", e.what());
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "\nerror: %s\n", e.what());
        return 1;
    }
    return usage();
}
