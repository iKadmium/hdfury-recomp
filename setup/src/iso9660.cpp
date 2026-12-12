// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * ISO 9660 (ECMA-119): volume descriptors from sector 16 (type 1 primary,
 * type 2 supplementary -- Joliet when its escape sequence is %/@, %/C or
 * %/E -- 255 the terminator). A directory record: length (byte 0), extent
 * (little-endian u32 at 2), data length (u32 at 10), flags (25: bit 1 a
 * directory, bit 7 "more extents follow"), name length (32), name (33).
 * Records never cross a sector: a zero length means skip to the next one.
 */
#include "hdfury/setup/iso9660.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace hdfury::setup {
namespace {

uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }

/* A Joliet name (UCS-2, big-endian) to UTF-8. */
std::string ucs2be_to_utf8(const uint8_t* p, size_t n)
{
    std::string s;
    for (size_t i = 0; i + 1 < n; i += 2) {
        const uint32_t c = (uint32_t)p[i] << 8 | p[i + 1];
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 0x3F)); }
        else { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | ((c >> 6) & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    }
    return s;
}

/* "NAME.EXT;1" -> "NAME.EXT" (and a bare trailing '.' gone, as for "NAME.;1") */
std::string strip_version(std::string s)
{
    if (const size_t v = s.rfind(';'); v != std::string::npos) s.resize(v);
    if (!s.empty() && s.back() == '.') s.pop_back();
    return s;
}

}  // namespace

Iso9660::Iso9660(const Source& src) : src_(src)
{
    if (src.size() < 17 * 2048) throw Error("not a disc image (too small)");
    uint8_t vd[2048];
    uint8_t root_primary[34] = {}, root_joliet[34] = {};
    bool have_primary = false;
    for (uint32_t s = 16; s < 64; s++) {
        src.read((uint64_t)s * 2048, vd, sizeof vd);
        if (std::memcmp(vd + 1, "CD001", 5) != 0) throw Error("not an ISO 9660 image (is it still encrypted?)");
        if (vd[0] == 255) break;
        if (vd[0] == 1 && !have_primary) {
            std::memcpy(root_primary, vd + 156, 34);
            block_ = le16(vd + 128);
            have_primary = true;
        } else if (vd[0] == 2 && vd[88] == '%' && vd[89] == '/' && (vd[90] == '@' || vd[90] == 'C' || vd[90] == 'E')) {
            std::memcpy(root_joliet, vd + 156, 34);
            joliet_ = true;
        }
    }
    if (!have_primary) throw Error("not an ISO 9660 image (no primary volume)");
    if (block_ != 2048) throw Error("unexpected ISO block size");
    const uint8_t* root = joliet_ ? root_joliet : root_primary;

    struct Dir { std::string path; uint32_t lba, size; };
    std::vector<Dir> todo{ { "", le32(root + 2), le32(root + 10) } };
    std::vector<uint8_t> buf;
    while (!todo.empty()) {
        const Dir d = todo.back();
        todo.pop_back();
        if (d.size > 64u << 20) throw Error("directory too large: " + d.path);
        buf.resize(d.size);
        src.read((uint64_t)d.lba * block_, buf.data(), d.size);
        IsoEntry* pending = nullptr;   /* a file whose further extents follow */
        for (uint32_t o = 0; o < d.size;) {
            const uint8_t len = buf[o];
            if (len == 0) { o = (o / block_ + 1) * block_; continue; }   /* rest of this sector unused */
            if (o + len > d.size || len < 34) throw Error("bad directory record in " + d.path);
            const uint8_t* r = buf.data() + o;
            o += len;
            const uint8_t nlen = r[32];
            if (33u + nlen > len) throw Error("bad directory record in " + d.path);
            if (nlen == 1 && (r[33] == 0 || r[33] == 1)) continue;   /* "." and ".." */
            /* (this disc's Joliet names keep the ";1" too) */
            const std::string name = strip_version(joliet_ ? ucs2be_to_utf8(r + 33, nlen) : std::string((const char*)r + 33, nlen));
            const std::string path = d.path.empty() ? name : d.path + "/" + name;
            const uint8_t flags = r[25];
            const uint32_t lba = le32(r + 2), bytes = le32(r + 10);
            if (flags & 2) {
                entries_.push_back({ path, true, 0, {} });
                todo.push_back({ path, lba, bytes });
                pending = nullptr;
                continue;
            }
            if (pending && pending->path == path) {   /* another extent of the same file */
                pending->extents.push_back({ lba, bytes });
                pending->size += bytes;
            } else {
                entries_.push_back({ path, false, bytes, { { lba, bytes } } });
                pending = &entries_.back();
            }
            if (!(flags & 0x80)) pending = nullptr;
        }
    }
    std::sort(entries_.begin(), entries_.end(), [](const IsoEntry& a, const IsoEntry& b) { return a.path < b.path; });
}

const IsoEntry* Iso9660::find(std::string_view path) const
{
    for (const IsoEntry& e : entries_) if (e.path == path) return &e;
    return nullptr;
}

void Iso9660::read(const IsoEntry& e, uint64_t off, void* dst, size_t n) const
{
    if (off > e.size || n > e.size - off) throw Error("read past the end of " + e.path);
    auto* p = static_cast<uint8_t*>(dst);
    for (const auto& [lba, bytes] : e.extents) {
        if (!n) break;
        if (off >= bytes) { off -= bytes; continue; }
        const size_t take = (size_t)std::min<uint64_t>(n, bytes - off);
        src_.read((uint64_t)lba * block_ + off, p, take);
        p += take; n -= take; off = 0;
    }
    if (n) throw Error("short file " + e.path);
}

std::vector<uint8_t> Iso9660::read_all(const IsoEntry& e) const
{
    std::vector<uint8_t> v((size_t)e.size);
    if (!v.empty()) read(e, 0, v.data(), v.size());
    return v;
}

void Iso9660::extract(const IsoEntry& e, const std::filesystem::path& path, Progress& progress) const
{
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw Error("cannot create " + path.string());
    std::vector<uint8_t> chunk(4u << 20);
    for (uint64_t off = 0; off < e.size;) {
        if (progress.cancelled()) throw Error("cancelled");
        const size_t n = (size_t)std::min<uint64_t>(chunk.size(), e.size - off);
        read(e, off, chunk.data(), n);
        out.write((const char*)chunk.data(), (std::streamsize)n);
        if (!out) throw Error("cannot write " + path.string());
        off += n;
        progress.advance(n);
    }
}

}  // namespace hdfury::setup
