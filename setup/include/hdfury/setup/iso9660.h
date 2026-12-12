// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * An ISO 9660 image (ECMA-119), as a PS3 disc dump is once its disc-level
 * encryption is off: the file tree, and each file's bytes. Joliet names are
 * used when the image has them (their case is the real one), the primary
 * volume's otherwise; files split across several extents are joined.
 */
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hdfury/setup/source.h"

namespace hdfury::setup {

struct IsoEntry {
    std::string path;    /* "PS3_GAME/USRDIR/EBOOT.BIN": '/' separated, no leading '/' */
    bool dir = false;
    uint64_t size = 0;
    std::vector<std::pair<uint32_t, uint32_t>> extents;   /* (first sector, bytes) */
};

class Iso9660 {
public:
    explicit Iso9660(const Source& src);   /* reads the tree; throws Error if it is not an ISO 9660 image */
    const std::vector<IsoEntry>& entries() const { return entries_; }
    const IsoEntry* find(std::string_view path) const;   /* exact path, or nullptr */
    bool joliet() const { return joliet_; }
    /* n bytes of file e from offset off */
    void read(const IsoEntry& e, uint64_t off, void* dst, size_t n) const;
    std::vector<uint8_t> read_all(const IsoEntry& e) const;
    /* file e to path (directories made); progress advances by its bytes */
    void extract(const IsoEntry& e, const std::filesystem::path& path, Progress& progress) const;

private:
    const Source& src_;
    std::vector<IsoEntry> entries_;
    bool joliet_ = false;
    uint32_t block_ = 2048;
};

}  // namespace hdfury::setup
