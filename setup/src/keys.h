// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The publicly known PS3 keys the setup tool needs, as data (docs/PLAN.md,
 * packaging: embedded as the other PS3 ports do). Values as published on
 * PSDevWiki; each is checked by its result (a package's item names, a
 * decrypted file against its known hash), not trusted blindly.
 */
#pragma once
#include <cstdint>

namespace hdfury::setup::keys {

/* Retail PS3 packages (revision 0x8000, type 1): the data area's AES-128-CTR key. */
extern const uint8_t kPkgPs3[16];

}  // namespace hdfury::setup::keys
