// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A PS3 package (.pkg): a game update, as Sony's update server serves it.
 * The items (files and directories, paths relative to the title's directory
 * under /dev_hdd0/game) and their bytes, decrypted.
 */
#pragma once
#include <string>
#include <vector>

#include "hdfury/setup/source.h"

namespace hdfury::setup {

struct PkgItem {
    std::string path;     /* "USRDIR/EBOOT.BIN" */
    bool dir = false;
    uint64_t offset = 0;  /* into the package's data area */
    uint64_t size = 0;
    uint32_t flags = 0;
};

class Pkg {
public:
    explicit Pkg(const Source& src);   /* reads the header and the item table; throws Error */
    const std::string& content_id() const { return content_id_; }   /* "EP9000-BCES00664_00-WHDPATCH25100000" */
    std::string title_id() const;                                    /* "BCES00664" */
    const std::vector<PkgItem>& items() const { return items_; }
    const PkgItem* find(const std::string& path) const;
    void read(const PkgItem& it, uint64_t off, void* dst, size_t n) const;
    std::vector<uint8_t> read_all(const PkgItem& it) const;
    /* every item under dir (the title's directory); progress advances by bytes */
    void install(const std::filesystem::path& dir, Progress& progress) const;
    uint64_t payload_bytes() const;   /* the files' total size */

private:
    void decrypt(uint64_t off, uint8_t* dst, size_t n) const;   /* data area bytes [off, off+n) */
    const Source& src_;
    std::string content_id_;
    uint64_t data_offset_ = 0, data_size_ = 0;
    uint8_t iv_[16] = {};
    std::vector<PkgItem> items_;
};

}  // namespace hdfury::setup
