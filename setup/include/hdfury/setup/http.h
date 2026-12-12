// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * HTTP GET for the setup tool: Sony's update list and the update packages.
 * An interface, so a front end can supply its platform's client (Android);
 * make_http() is the built-in one: plain HTTP, and HTTPS that trusts only
 * Sony's own root certificate (SCEI DNAS Root 05, setup/certs/: the update
 * server's chain ends there, and standard trust stores do not have it).
 */
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "hdfury/setup/source.h"

namespace hdfury::setup {

class Http {
public:
    virtual ~Http() = default;
    /* GET url (redirects followed). on_length is told the body's size when
     * known; sink gets the body in pieces. Throws Error (no connection, a
     * status other than 200, a certificate that does not lead to Sony's root). */
    virtual void get(const std::string& url, const std::function<void(uint64_t)>& on_length,
                     const std::function<void(const uint8_t*, size_t)>& sink, Progress& progress) = 0;
};

std::unique_ptr<Http> make_http();

}  // namespace hdfury::setup
