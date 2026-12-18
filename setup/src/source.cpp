// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/setup/source.h"

#include <cstdio>
#include <mutex>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hdfury::setup {
namespace {

/* A file through stdio with 64-bit seeks; one lock serialises seek + read. */
class FileSource final : public Source {
public:
    explicit FileSource(const std::filesystem::path& p)
    {
#ifdef _WIN32
        f_ = _wfopen(p.c_str(), L"rb");
#else
        f_ = std::fopen(p.c_str(), "rb");
#endif
        if (!f_) throw Error("cannot open " + p.string());
        std::error_code ec;
        size_ = std::filesystem::file_size(p, ec);
        if (ec) { std::fclose(f_); throw Error("cannot size " + p.string()); }
        name_ = p.string();
    }
    ~FileSource() override { std::fclose(f_); }
    uint64_t size() const override { return size_; }
    void read(uint64_t off, void* dst, size_t n) const override
    {
        if (off > size_ || n > size_ - off) throw Error("read past the end of " + name_);
        std::lock_guard<std::mutex> lk(mu_);
#ifdef _WIN32
        const int s = _fseeki64(f_, (long long)off, SEEK_SET);
#else
        const int s = fseeko(f_, (off_t)off, SEEK_SET);
#endif
        if (s != 0 || std::fread(dst, 1, n, f_) != n) throw Error("cannot read " + name_);
    }

private:
    std::FILE* f_ = nullptr;
    uint64_t size_ = 0;
    std::string name_;
    mutable std::mutex mu_;
};

#ifndef _WIN32
class FdSource final : public Source {
public:
    FdSource(int fd, bool owned) : fd_(fd), owned_(owned)
    {
        struct stat st {};
        if (fstat(fd, &st) != 0) {
            if (owned_) close(fd_);
            throw Error("cannot size the file");
        }
        size_ = (uint64_t)st.st_size;
    }
    ~FdSource() override { if (owned_) close(fd_); }
    uint64_t size() const override { return size_; }
    void read(uint64_t off, void* dst, size_t n) const override
    {
        if (off > size_ || n > size_ - off) throw Error("read past the end of the file");
        auto* p = static_cast<uint8_t*>(dst);
        while (n) {
            const ssize_t r = pread(fd_, p, n, (off_t)off);
            if (r <= 0) throw Error("cannot read the file");
            p += r; off += (uint64_t)r; n -= (size_t)r;
        }
    }

private:
    int fd_;
    bool owned_;
    uint64_t size_ = 0;
};

UriOpener g_uri_opener = nullptr;
#endif

}  // namespace

std::unique_ptr<Source> open_file(const std::filesystem::path& path)
{
#ifndef _WIN32
    const std::string s = path.string();
    if (g_uri_opener && s.rfind("content://", 0) == 0) {
        const int fd = g_uri_opener(s);
        if (fd < 0) throw Error("cannot open " + s);
        return std::make_unique<FdSource>(fd, true);
    }
#endif
    return std::make_unique<FileSource>(path);
}
#ifndef _WIN32
std::unique_ptr<Source> open_fd(int fd) { return std::make_unique<FdSource>(fd, false); }
void set_uri_opener(UriOpener opener) { g_uri_opener = opener; }
#endif

Progress& quiet()
{
    static Progress p;
    return p;
}

void write_file(const std::filesystem::path& path, const void* data, size_t n)
{
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
#ifdef _WIN32
    std::FILE* f = _wfopen(path.c_str(), L"wb");
#else
    std::FILE* f = std::fopen(path.c_str(), "wb");
#endif
    if (!f) throw Error("cannot create " + path.string());
    const bool ok = std::fwrite(data, 1, n, f) == n;
    if (std::fclose(f) != 0 || !ok) throw Error("cannot write " + path.string());
}

}  // namespace hdfury::setup
