// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A PS3 SELF (signed ELF): the game's EBOOT.BIN as an update ships it, to
 * the plain ELF the recompiler and the game load. NPDRM application SELFs
 * with a free licence (what patches are) are what this handles.
 */
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace hdfury::setup {

/* The ELF inside a SELF's bytes; throws Error (an unsupported kind, a key
 * revision not known here, a damaged file). */
std::vector<uint8_t> decrypt_self(const std::vector<uint8_t>& self);

/* SHA-256 of bytes (lower-case hex), for checking results. */
std::string sha256_hex(const std::vector<uint8_t>& bytes);

}  // namespace hdfury::setup
