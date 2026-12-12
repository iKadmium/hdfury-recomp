// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * PARAM.SFO layout (little-endian): "\0PSF", version, key table offset, data
 * table offset, entry count; then 16-byte entries: key offset (u16, into the
 * key table), format (u16: 0x0004 / 0x0204 UTF-8, 0x0404 u32), used length,
 * maximum length, data offset (into the data table).
 */
#include "hdfury/setup/sfo.h"

#include <cstring>

#include "hdfury/setup/source.h"

namespace hdfury::setup {
namespace {
uint32_t le32(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
}  // namespace

Sfo::Sfo(const std::vector<uint8_t>& b)
{
    if (b.size() < 20 || std::memcmp(b.data(), "\0PSF", 4) != 0) throw Error("not a PARAM.SFO");
    const uint32_t keys = le32(&b[8]), data = le32(&b[12]), n = le32(&b[16]);
    if (n > 4096 || 20 + 16ull * n > b.size() || keys > b.size() || data > b.size()) throw Error("damaged PARAM.SFO");
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t* e = &b[20 + 16 * i];
        const uint32_t ko = keys + le16(e), fmt = le16(e + 2), len = le32(e + 4), dof = data + le32(e + 12);
        if (ko >= b.size() || dof > b.size() || len > b.size() - dof) throw Error("damaged PARAM.SFO");
        const char* k = (const char*)&b[ko];
        const std::string key(k, strnlen(k, b.size() - ko));
        if (fmt == 0x0404 && len >= 4) numbers_[key] = le32(&b[dof]);
        else if (fmt == 0x0004 || fmt == 0x0204) {
            const char* s = (const char*)&b[dof];
            strings_[key] = std::string(s, strnlen(s, len));
        }
    }
}

std::optional<std::string> Sfo::str(const std::string& key) const
{
    auto it = strings_.find(key);
    return it == strings_.end() ? std::nullopt : std::optional<std::string>(it->second);
}

std::optional<uint32_t> Sfo::num(const std::string& key) const
{
    auto it = numbers_.find(key);
    return it == numbers_.end() ? std::nullopt : std::optional<uint32_t>(it->second);
}

}  // namespace hdfury::setup
