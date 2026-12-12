// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/setup/install.h"

#include <algorithm>
#include <memory>

#include "hdfury/setup/iso9660.h"
#include "hdfury/setup/pkg.h"
#include "hdfury/setup/self.h"
#include "hdfury/setup/sfo.h"

namespace hdfury::setup {
namespace {

/* The disc: the right game, extracted (its firmware update, PS3_UPDATE, left out). */
void extract_disc(const Iso9660& iso, const std::filesystem::path& out, InstallReport& rep, Progress& progress)
{
    const IsoEntry* sfo_e = iso.find("PS3_GAME/PARAM.SFO");
    if (!sfo_e) throw Error("this disc image has no PS3_GAME/PARAM.SFO: not a PS3 game disc");
    const Sfo sfo(iso.read_all(*sfo_e));
    rep.disc_title = sfo.str("TITLE_ID").value_or("?");
    rep.disc_version = sfo.str("APP_VER").value_or(sfo.str("VERSION").value_or("?"));
    if (rep.disc_title != kTitleId)
        throw Error("this disc is " + rep.disc_title + " (" + sfo.str("TITLE").value_or("?") + "); this port needs " + kTitleId +
                    ", WipEout HD Fury (Europe)");
    std::vector<const IsoEntry*> files;
    uint64_t total = 0;
    for (const IsoEntry& e : iso.entries()) {
        if (e.dir) continue;
        if (e.path != "PS3_DISC.SFB" && e.path.rfind("PS3_GAME/", 0) != 0) continue;
        files.push_back(&e);
        total += e.size;
    }
    progress.stage("Copying the disc", total);
    for (const IsoEntry* e : files) iso.extract(*e, out / std::filesystem::path(e->path), progress);
    rep.disc_files = files.size();
    rep.disc_bytes = total;
}

struct Update {
    std::filesystem::path path;
    std::unique_ptr<Source> src;
    std::unique_ptr<Pkg> pkg;
    std::string version;
};

/* The updates: each one this game's, the chain complete, in order. */
std::vector<Update> open_updates(const std::vector<std::filesystem::path>& paths)
{
    std::vector<Update> ups;
    for (const auto& p : paths) {
        Update u;
        u.path = p;
        u.src = open_file(p);
        try {
            u.pkg = std::make_unique<Pkg>(*u.src);
        } catch (const Error& e) {
            throw Error(p.filename().string() + ": " + e.what());
        }
        if (u.pkg->title_id() != kTitleId)
            throw Error(p.filename().string() + " is an update for " + u.pkg->title_id() + ", not " + kTitleId);
        const PkgItem* sfo_i = u.pkg->find("PARAM.SFO");
        if (!sfo_i) throw Error(p.filename().string() + " has no PARAM.SFO");
        u.version = Sfo(u.pkg->read_all(*sfo_i)).str("APP_VER").value_or("");
        if (u.version.empty()) throw Error(p.filename().string() + " has no version in its PARAM.SFO");
        ups.push_back(std::move(u));
    }
    std::sort(ups.begin(), ups.end(), [](const Update& a, const Update& b) { return a.version < b.version; });
    std::string missing;
    for (const char* v : kUpdateChain)
        if (std::none_of(ups.begin(), ups.end(), [&](const Update& u) { return u.version == v; })) missing += std::string(" ") + v;
    if (!missing.empty()) throw Error("missing update package(s):" + missing + " (all four are needed: each builds on the last)");
    return ups;
}

}  // namespace

InstallReport install(const InstallOptions& opt, Progress& progress)
{
    InstallReport rep;
    if (opt.data_root.empty()) throw Error("no destination given");
    /* the updates first: they are small, and a bad one should stop us before 2 GB are copied */
    progress.stage("Checking the updates", 0);
    std::vector<Update> ups = open_updates(opt.updates);

    progress.stage("Reading the disc image", 0);
    const auto iso_src = open_file(opt.iso);
    const Iso9660 iso(*iso_src);
    extract_disc(iso, opt.data_root / "extracted" / "disc", rep, progress);

    const std::filesystem::path game = opt.data_root / "hdd0" / "game" / kTitleId;
    for (const Update& u : ups) {
        progress.stage("Installing update " + u.version, u.pkg->payload_bytes());
        u.pkg->install(game, progress);
        for (const PkgItem& it : u.pkg->items()) rep.update_files += it.dir ? 0 : 1;
        rep.installed_version = u.version;
    }
    /* elf/EBOOT.elf: the 02.51 EBOOT.BIN decrypted, and checked: it must be the
     * executable this port was built from */
    progress.stage("Decrypting the game's executable", 0);
    const auto eb = open_file(game / "USRDIR" / "EBOOT.BIN");
    std::vector<uint8_t> self((size_t)eb->size());
    eb->read(0, self.data(), self.size());
    const std::vector<uint8_t> elf = decrypt_self(self);
    if (sha256_hex(elf) != kEbootSha256)
        throw Error("the decrypted executable is not the one this port was built from (a different version of the game?)");
    write_file(opt.data_root / "elf" / "EBOOT.elf", elf.data(), elf.size());
    rep.eboot_written = true;
    return rep;
}

void extract_eboot(const std::filesystem::path& pkg_0251, const std::filesystem::path& out_elf)
{
    const auto src = open_file(pkg_0251);
    const Pkg pkg(*src);
    if (pkg.title_id() != kTitleId) throw Error(pkg_0251.string() + " is not an update for " + kTitleId);
    const PkgItem* item = pkg.find("USRDIR/EBOOT.BIN");
    if (!item) throw Error(pkg_0251.string() + " has no USRDIR/EBOOT.BIN (not the 02.51 update?)");
    const std::vector<uint8_t> elf = decrypt_self(pkg.read_all(*item));
    if (sha256_hex(elf) != kEbootSha256)
        throw Error("the decrypted executable is not the one this port was built from (not the 02.51 update?)");
    std::error_code ec;
    /* Already there and right: left alone, so its date does not make a build redo work. */
    if (std::filesystem::exists(out_elf, ec)) {
        const auto cur = open_file(out_elf);
        std::vector<uint8_t> have((size_t)cur->size());
        cur->read(0, have.data(), have.size());
        if (have == elf) return;
    }
    if (out_elf.has_parent_path()) std::filesystem::create_directories(out_elf.parent_path(), ec);
    write_file(out_elf, elf.data(), elf.size());
}

}  // namespace hdfury::setup
