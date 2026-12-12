// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * PARAM.SFO: a title's metadata (TITLE_ID, APP_VER, CATEGORY, ...).
 */
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hdfury::setup {

class Sfo {
public:
    explicit Sfo(const std::vector<uint8_t>& bytes);   /* throws Error if it is not one */
    std::optional<std::string> str(const std::string& key) const;
    std::optional<uint32_t> num(const std::string& key) const;
    const std::map<std::string, std::string>& strings() const { return strings_; }
    const std::map<std::string, uint32_t>& numbers() const { return numbers_; }

private:
    std::map<std::string, std::string> strings_;
    std::map<std::string, uint32_t> numbers_;
};

}  // namespace hdfury::setup
