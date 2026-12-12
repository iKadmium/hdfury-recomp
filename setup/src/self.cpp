// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * SELF layout (big-endian), as described publicly (PSDevWiki, "SELF File
 * Format and Decryption"):
 *   SCE header (0x20): "SCE\0", version, key revision (u16 at 8), header type
 *     (u16 at 0xA, 1 = SELF), metadata offset (u32 at 0xC, from 0x20), header
 *     length (u64 at 0x10), data length (u64 at 0x18).
 *   Extended header (at 0x20, u64s): type, application info offset, ELF
 *     header offset, program header offset, section header offset, section
 *     info offset, version offset, control info offset, control info size.
 *   Application info: auth id (u64), vendor id (u32), self type (u32: 8 an
 *     NPDRM application), version (u64).
 *   Control info: entries of type (u32), size (u32), more (u64); type 3 is the
 *     NPDRM block: "NPD\0", version, licence type (u32: 3 free), app type,
 *     content id, digests.
 *   Metadata info (0x40 at 0x20 + metadata offset): key, 16 zero bytes, IV,
 *     16 zero bytes. For NPDRM it is decrypted twice: AES-128-CBC (IV 0) with
 *     the klicensee unwrapped by the klicensee key (AES-128-ECB), then
 *     AES-256-CBC with the key revision's ERK/RIV. Zero padding: right keys.
 *   Then, to the end of the header, AES-128-CTR with that key and IV: the
 *     metadata header (0x20: ..., section count u32 at 0xC, key count u32 at
 *     0x10), section headers (0x30: data offset u64, data size u64, type u32
 *     (2 a program segment), program index u32, hashed, hash index,
 *     encrypted u32 (3 yes), key index u32, IV index u32, compressed u32 (2
 *     yes)), then the keys (16 bytes each).
 * Each program segment: AES-128-CTR with its key and IV, then inflated
 * (zlib) when compressed, to its program header's file size. The ELF: its
 * header, program headers and section headers are in the SELF in the clear.
 */
#include "hdfury/setup/self.h"

#include <algorithm>
#include <cstring>
#include <string>

#include <mbedtls/aes.h>
#include <mbedtls/sha256.h>
#include <miniz.h>

#include "hdfury/setup/source.h"
#include "keys.h"

namespace hdfury::setup {
namespace {

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

void need(bool ok, const char* what) { if (!ok) throw Error(std::string("damaged executable (") + what + ")"); }

/* AES-128-CTR over buf (the counter a 128-bit big-endian number from iv). */
void aes_ctr(const uint8_t key[16], const uint8_t iv[16], uint8_t* buf, size_t n)
{
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    mbedtls_aes_setkey_enc(&a, key, 128);
    uint8_t ctr[16], stream[16];
    std::memcpy(ctr, iv, 16);
    size_t off = 0;
    mbedtls_aes_crypt_ctr(&a, n, &off, ctr, stream, buf, buf);
    mbedtls_aes_free(&a);
}

void aes_cbc_decrypt(const uint8_t* key, unsigned bits, const uint8_t iv_in[16], uint8_t* buf, size_t n)
{
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    mbedtls_aes_setkey_dec(&a, key, bits);
    uint8_t iv[16];
    std::memcpy(iv, iv_in, 16);
    mbedtls_aes_crypt_cbc(&a, MBEDTLS_AES_DECRYPT, n, iv, buf, buf);
    mbedtls_aes_free(&a);
}

}  // namespace

std::string sha256_hex(const std::vector<uint8_t>& bytes)
{
    uint8_t h[32];
    mbedtls_sha256(bytes.data(), bytes.size(), h, 0);
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (uint8_t b : h) { s += hex[b >> 4]; s += hex[b & 15]; }
    return s;
}

std::vector<uint8_t> decrypt_self(const std::vector<uint8_t>& s)
{
    const size_t n = s.size();
    need(n >= 0x90 && std::memcmp(s.data(), "SCE\0", 4) == 0, "not a SELF");
    const uint8_t* p = s.data();
    const uint16_t revision = be16(p + 8), header_type = be16(p + 0xA);
    const uint32_t meta_off = be32(p + 0xC);
    const uint64_t header_len = be64(p + 0x10);
    if (header_type != 1) throw Error("not a SELF (header type " + std::to_string(header_type) + ")");
    need(header_len <= n, "header length");
    const uint64_t appinfo = be64(p + 0x28), elf_off = be64(p + 0x30), phdr_off = be64(p + 0x38), shdr_off = be64(p + 0x40);
    const uint64_t ctrl_off = be64(p + 0x58), ctrl_size = be64(p + 0x60);
    need(appinfo + 0x20 <= n && elf_off + 0x40 <= n && ctrl_off + ctrl_size <= n, "extended header");
    const uint32_t self_type = be32(p + appinfo + 0xC);
    if (self_type != 8) throw Error("not an NPDRM application (self type " + std::to_string(self_type) + "): not supported");

    /* the licence: only free (a patch's) is supported */
    uint32_t licence = 0;
    for (uint64_t o = ctrl_off; o + 0x10 <= ctrl_off + ctrl_size;) {
        const uint32_t type = be32(p + o), size = be32(p + o + 4);
        need(size >= 0x10 && o + size <= ctrl_off + ctrl_size, "control info");
        if (type == 3) {
            need(size >= 0x20 && std::memcmp(p + o + 0x10, "NPD\0", 4) == 0, "NPDRM block");
            licence = be32(p + o + 0x18);
        }
        o += size;
        if (!be64(p + o - size + 8)) break;   /* no more entries */
    }
    if (licence != 3) throw Error("this executable needs a licence file (NPDRM licence type " + std::to_string(licence) + "): not supported");

    const keys::SelfKey* key = nullptr;
    for (unsigned i = 0; i < keys::kNpdrmSelfCount; i++) if (keys::kNpdrmSelf[i].revision == revision) key = &keys::kNpdrmSelf[i];
    if (!key) throw Error("unknown executable key revision 0x" + std::to_string(revision) + " (not this game's 02.51 update?)");

    /* the metadata info */
    const uint64_t info_off = 0x20ull + meta_off;
    need(info_off + 0x40 <= header_len, "metadata offset");
    uint8_t info[0x40];
    std::memcpy(info, p + info_off, sizeof info);
    {
        uint8_t klic[16];
        mbedtls_aes_context a;
        mbedtls_aes_init(&a);
        mbedtls_aes_setkey_dec(&a, keys::kNpKlicKey, 128);
        mbedtls_aes_crypt_ecb(&a, MBEDTLS_AES_DECRYPT, keys::kNpKlicFree, klic);
        mbedtls_aes_free(&a);
        const uint8_t zero_iv[16] = {};
        aes_cbc_decrypt(klic, 128, zero_iv, info, sizeof info);
    }
    aes_cbc_decrypt(key->erk, 256, key->riv, info, sizeof info);
    for (int i = 0; i < 16; i++)
        if (info[16 + i] || info[48 + i]) throw Error("this executable did not decrypt (wrong keys for it?)");

    /* the metadata headers, the section headers, the keys */
    std::vector<uint8_t> meta(p + info_off + 0x40, p + header_len);
    aes_ctr(info, info + 32, meta.data(), meta.size());
    need(meta.size() >= 0x20, "metadata header");
    const uint32_t sections = be32(&meta[0xC]), key_count = be32(&meta[0x10]);
    need(sections < 1024 && key_count < 4096 && 0x20 + 0x30ull * sections + 16ull * key_count <= meta.size(), "metadata counts");
    const uint8_t* keytab = &meta[0x20 + 0x30 * (size_t)sections];

    /* the ELF: header, program headers, section headers in the clear */
    const uint8_t* eh = p + elf_off;
    need(std::memcmp(eh, "\x7F" "ELF", 4) == 0 && eh[4] == 2, "ELF header");
    const uint64_t e_phoff = be64(eh + 0x20), e_shoff = be64(eh + 0x28);
    const uint16_t e_phentsize = be16(eh + 0x36), e_phnum = be16(eh + 0x38), e_shentsize = be16(eh + 0x3A), e_shnum = be16(eh + 0x3C);
    need(e_phentsize == 0x38 && phdr_off + 0x38ull * e_phnum <= n, "program headers");
    need(!e_shnum || (e_shentsize == 0x40 && shdr_off + 0x40ull * e_shnum <= n), "section headers");
    uint64_t size = 0x40;
    size = std::max<uint64_t>(size, e_phoff + 0x38ull * e_phnum);
    for (unsigned i = 0; i < e_phnum; i++) {
        const uint8_t* ph = p + phdr_off + 0x38 * i;
        size = std::max<uint64_t>(size, be64(ph + 8) + be64(ph + 0x20));   /* p_offset + p_filesz */
    }
    if (e_shnum) size = std::max<uint64_t>(size, e_shoff + 0x40ull * e_shnum);
    need(size < (1ull << 31), "ELF size");
    std::vector<uint8_t> elf((size_t)size, 0);
    std::memcpy(elf.data(), eh, 0x40);
    std::memcpy(&elf[(size_t)e_phoff], p + phdr_off, 0x38 * (size_t)e_phnum);
    if (e_shnum) std::memcpy(&elf[(size_t)e_shoff], p + shdr_off, 0x40 * (size_t)e_shnum);

    for (uint32_t i = 0; i < sections; i++) {
        const uint8_t* sh = &meta[0x20 + 0x30 * (size_t)i];
        const uint64_t d_off = be64(sh), d_size = be64(sh + 8);
        const uint32_t type = be32(sh + 0x10), prog = be32(sh + 0x14), enc = be32(sh + 0x20);
        const uint32_t k_idx = be32(sh + 0x24), iv_idx = be32(sh + 0x28), comp = be32(sh + 0x2C);
        if (type != 2) continue;   /* only program segments carry the ELF's bytes */
        need(prog < e_phnum && d_off <= n && d_size <= n - d_off, "section");
        const uint8_t* ph = p + phdr_off + 0x38 * prog;
        const uint64_t p_offset = be64(ph + 8), p_filesz = be64(ph + 0x20);
        std::vector<uint8_t> data(p + d_off, p + d_off + d_size);
        if (enc == 3) {
            need(k_idx < key_count && iv_idx < key_count, "section key");
            aes_ctr(keytab + 16 * k_idx, keytab + 16 * iv_idx, data.data(), data.size());
        }
        if (comp == 2) {
            mz_ulong out_len = (mz_ulong)p_filesz;
            need(p_offset + p_filesz <= elf.size(), "segment size");
            const int rc = mz_uncompress(&elf[(size_t)p_offset], &out_len, data.data(), (mz_ulong)data.size());
            if (rc != MZ_OK || out_len != p_filesz) throw Error("damaged executable (a segment did not inflate)");
        } else {
            need(p_offset + data.size() <= elf.size() && data.size() <= p_filesz, "segment size");
            std::memcpy(&elf[(size_t)p_offset], data.data(), data.size());
        }
    }
    return elf;
}

}  // namespace hdfury::setup
