// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * PS3 package layout (big-endian; PSDevWiki, "PKG files"):
 *   0x00 magic 7F 'P' 'K' 'G'      0x04 revision (0x8000 retail, 0x0000 debug)
 *   0x06 type (1 PS3, 2 PSP/Vita)  0x14 item count
 *   0x20 data area offset (u64)    0x28 data area size (u64)
 *   0x30 content id (36 chars)     0x70 the data area's IV (16 bytes)
 * A retail PS3 package's data area is one AES-128-CTR stream: block i (16
 * bytes from its start) is XORed with AES(key, IV + i), the IV a 128-bit
 * big-endian counter. It starts with the item table, 32 bytes an item:
 *   name offset (u32), name size (u32), data offset (u64), data size (u64),
 *   flags (u32: low byte the kind, 4 a directory; bit 31 overwrite), padding;
 * offsets from the data area's start, the names in the stream too.
 */
#include "hdfury/setup/pkg.h"

#include <algorithm>
#include <cstring>
#include <fstream>

#include <mbedtls/aes.h>

#include "keys.h"

namespace hdfury::setup {
namespace {
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
}  // namespace

Pkg::Pkg(const Source& src) : src_(src)
{
    uint8_t h[0xC0];
    if (src.size() < sizeof h) throw Error("not a package (too small)");
    src.read(0, h, sizeof h);
    if (std::memcmp(h, "\x7FPKG", 4) != 0) throw Error("not a PS3 package");
    const uint16_t rev = be16(h + 4), type = be16(h + 6);
    if (type != 1) throw Error("not a PS3 package (a PSP or Vita one)");
    if (rev != 0x8000) throw Error("not a retail package (a debug one: not supported)");
    const uint32_t count = be32(h + 0x14);
    data_offset_ = be64(h + 0x20);
    data_size_ = be64(h + 0x28);
    content_id_.assign((const char*)h + 0x30, strnlen((const char*)h + 0x30, 0x24));
    std::memcpy(iv_, h + 0x70, 16);
    if (data_offset_ > src.size() || data_size_ > src.size() - data_offset_) throw Error("damaged package (data area)");
    if (count > 100000 || 32ull * count > data_size_) throw Error("damaged package (item count)");

    std::vector<uint8_t> table(32 * (size_t)count);
    decrypt(0, table.data(), table.size());
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = &table[32 * (size_t)i];
        const uint32_t name_off = be32(e), name_len = be32(e + 4);
        PkgItem it;
        it.offset = be64(e + 8);
        it.size = be64(e + 16);
        it.flags = be32(e + 24);
        it.dir = (it.flags & 0xFF) == 0x04 || (it.flags & 0xFF) == 0x12;
        if (name_len == 0 || name_len > 1024 || name_off > data_size_ || name_len > data_size_ - name_off ||
            it.offset > data_size_ || it.size > data_size_ - it.offset)
            throw Error("damaged package (item " + std::to_string(i) + ")");
        std::string name(name_len, '\0');
        decrypt(name_off, (uint8_t*)name.data(), name_len);
        for (char c : name)
            if ((unsigned char)c < 0x20 || c == '\\' || c == ':') throw Error("damaged package (item name)");
        if (name.find("..") != std::string::npos || name.front() == '/') throw Error("damaged package (item path)");
        it.path = name;
        items_.push_back(std::move(it));
    }
}

std::string Pkg::title_id() const
{
    /* "EP9000-BCES00664_00-...": the title is the 9 characters after the dash */
    return content_id_.size() >= 16 ? content_id_.substr(7, 9) : std::string();
}

const PkgItem* Pkg::find(const std::string& path) const
{
    for (const PkgItem& it : items_) if (it.path == path) return &it;
    return nullptr;
}

void Pkg::decrypt(uint64_t off, uint8_t* dst, size_t n) const
{
    if (off > data_size_ || n > data_size_ - off) throw Error("read past the end of the package's data");
    src_.read(data_offset_ + off, dst, n);
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, keys::kPkgPs3, 128);
    uint64_t block = off / 16;
    size_t skip = (size_t)(off % 16);
    for (size_t done = 0; done < n; block++) {
        uint8_t ctr[16], ks[16];
        std::memcpy(ctr, iv_, 16);
        uint64_t add = block;   /* IV + block, 128-bit big-endian */
        for (int i = 15; i >= 0 && add; i--) {
            const uint64_t s = (uint64_t)ctr[i] + (add & 0xFF);
            ctr[i] = (uint8_t)s;
            add = (add >> 8) + (s >> 8);
        }
        mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, ctr, ks);
        for (size_t k = skip; k < 16 && done < n; k++) dst[done++] ^= ks[k];
        skip = 0;
    }
    mbedtls_aes_free(&aes);
}

void Pkg::read(const PkgItem& it, uint64_t off, void* dst, size_t n) const
{
    if (off > it.size || n > it.size - off) throw Error("read past the end of " + it.path);
    decrypt(it.offset + off, static_cast<uint8_t*>(dst), n);
}

std::vector<uint8_t> Pkg::read_all(const PkgItem& it) const
{
    std::vector<uint8_t> v((size_t)it.size);
    if (!v.empty()) read(it, 0, v.data(), v.size());
    return v;
}

uint64_t Pkg::payload_bytes() const
{
    uint64_t t = 0;
    for (const PkgItem& it : items_) if (!it.dir) t += it.size;
    return t;
}

void Pkg::install(const std::filesystem::path& dir, Progress& progress) const
{
    std::vector<uint8_t> chunk(4u << 20);
    for (const PkgItem& it : items_) {
        const std::filesystem::path p = dir / std::filesystem::path(it.path);
        std::error_code ec;
        if (it.dir) { std::filesystem::create_directories(p, ec); continue; }
        /* bit 31: the item replaces a file already there; without it an
         * existing file is kept (the updates' later ICON0.PNGs leave the
         * first one in place) */
        if (!(it.flags & 0x80000000u) && std::filesystem::exists(p, ec)) { progress.advance(it.size); continue; }
        std::filesystem::create_directories(p.parent_path(), ec);
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        if (!out) throw Error("cannot create " + p.string());
        for (uint64_t off = 0; off < it.size;) {
            if (progress.cancelled()) throw Error("cancelled");
            const size_t n = (size_t)std::min<uint64_t>(chunk.size(), it.size - off);
            read(it, off, chunk.data(), n);
            out.write((const char*)chunk.data(), (std::streamsize)n);
            if (!out) throw Error("cannot write " + p.string());
            off += n;
            progress.advance(n);
        }
    }
}

}  // namespace hdfury::setup
