// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The setup library's basics: errors, the bytes it reads (a file, or on
 * Android a descriptor the system picker handed over) and progress reporting.
 * Everything in the library throws hdfury::setup::Error on failure; a front
 * end catches it at its boundary (the command line, JNI, the release UI).
 */
#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

namespace hdfury::setup {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/* Random-access bytes. read() fills all n bytes or throws. Safe to call
 * from several threads. */
class Source {
public:
    virtual ~Source() = default;
    virtual uint64_t size() const = 0;
    virtual void read(uint64_t offset, void* dst, size_t n) const = 0;
};

std::unique_ptr<Source> open_file(const std::filesystem::path& path);
#ifndef _WIN32
/* A descriptor the caller owns (Android's file picker); not closed here. */
std::unique_ptr<Source> open_fd(int fd);

/* What open_file cannot open by path: on Android, the content:// address the
 * system's file picker returns, which only Android's content resolver opens.
 * The front end, which can reach it (through SDL), registers this; it returns
 * a descriptor for the library to own, or -1. Without one, such a path fails
 * like any file that cannot be opened. */
using UriOpener = int (*)(const std::string& uri);
void set_uri_opener(UriOpener opener);
#endif

/* What a long operation reports, and how it is stopped. A front end
 * overrides what it shows; cancelled() returning true makes the operation
 * throw Error("cancelled") at its next step. */
class Progress {
public:
    virtual ~Progress() = default;
    /* a new stage, with the amount of work in it (bytes; 0 if unknown) */
    virtual void stage(const std::string& /*what*/, uint64_t /*total*/) {}
    /* that much more of the stage done */
    virtual void advance(uint64_t /*delta*/) {}
    virtual bool cancelled() { return false; }
};

/* A Progress that shows nothing (for callers that pass none). */
Progress& quiet();

/* Write n bytes to path, creating its directories; throws on failure. */
void write_file(const std::filesystem::path& path, const void* data, size_t n);

}  // namespace hdfury::setup
