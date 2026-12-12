// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The publicly known PS3 keys the setup tool needs, as data (docs/PLAN.md,
 * packaging: embedded as the other PS3 ports do). Values only, from the
 * published key lists (the package key: PSDevWiki; the NPDRM values: the
 * key list in RPCS3's public source, rpcs3/Crypto/key_vault.{h,cpp} on
 * master, values only -- no code taken). Each is checked by its result (a
 * package's item names; zero padding in a SELF's decrypted metadata info;
 * the decrypted EBOOT against its known SHA-256), not trusted blindly.
 */
#pragma once
#include <cstdint>

namespace hdfury::setup::keys {

/* Retail PS3 packages (revision 0x8000, type 1): the data area's AES-128-CTR key. */
extern const uint8_t kPkgPs3[16];

/* NPDRM: the klicensee of free-licence content (patches), and the key that
 * unwraps a klicensee before it is used on a SELF's metadata info. */
extern const uint8_t kNpKlicFree[16];
extern const uint8_t kNpKlicKey[16];

/* NPDRM application SELFs (self type 8): the metadata info's AES-256-CBC
 * key and IV, by the SELF's key revision. */
struct SelfKey {
    uint16_t revision;
    uint8_t erk[32];
    uint8_t riv[16];
};
extern const SelfKey kNpdrmSelf[];
extern const unsigned kNpdrmSelfCount;

}  // namespace hdfury::setup::keys
