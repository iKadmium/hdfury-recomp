// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/setup/updates.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>

#include <mbedtls/sha1.h>

#include "hdfury/setup/install.h"

namespace hdfury::setup {
namespace {

std::string hex(const uint8_t* p, size_t n)
{
    static const char* h = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) { s += h[p[i] >> 4]; s += h[p[i] & 15]; }
    return s;
}

std::string lower(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

/* attr="value" inside one element's text */
std::string attr(const std::string& el, const std::string& name)
{
    const std::string key = " " + name + "=\"";
    const size_t a = el.find(key);
    if (a == std::string::npos) return {};
    const size_t b = el.find('"', a + key.size());
    return b == std::string::npos ? std::string() : el.substr(a + key.size(), b - a - key.size());
}

}  // namespace

std::string UpdatePackage::file_name() const
{
    const size_t s = url.rfind('/');
    return s == std::string::npos ? url : url.substr(s + 1);
}

std::vector<UpdatePackage> fetch_update_list(Http& http, Progress& progress, const std::string& title_in)
{
    const std::string title = title_in.empty() ? kTitleId : title_in;
    const std::string url = "https://a0.ww.np.dl.playstation.net/tpl/np/" + title + "/" + title + "-ver.xml";
    progress.stage("Asking Sony's server for the game's updates", 0);
    std::string xml;
    http.get(url, [](uint64_t) {}, [&](const uint8_t* p, size_t n) {
        xml.append((const char*)p, n);
        if (xml.size() > (1u << 20)) throw Error("the update list is unexpectedly large");
    }, progress);
    if (xml.find("<titlepatch") == std::string::npos) throw Error("Sony's server did not send an update list for " + title);
    std::vector<UpdatePackage> list;
    for (size_t at = 0; (at = xml.find("<package ", at)) != std::string::npos;) {
        const size_t end = xml.find('>', at);
        if (end == std::string::npos) break;
        const std::string el = xml.substr(at, end - at);
        at = end;
        UpdatePackage p;
        p.version = attr(el, "version");
        p.url = attr(el, "url");
        p.sha1 = lower(attr(el, "sha1sum"));
        const std::string size = attr(el, "size");
        p.size = size.empty() ? 0 : std::stoull(size);
        if (p.version.empty() || p.url.empty()) continue;
        list.push_back(p);
    }
    if (list.empty()) throw Error("Sony's update list for " + title + " names no packages");
    std::sort(list.begin(), list.end(), [](const UpdatePackage& a, const UpdatePackage& b) { return a.version < b.version; });
    return list;
}

std::string package_sha1(const std::filesystem::path& path)
{
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(path, ec);
    if (ec || size < 32) return {};
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    mbedtls_sha1_context c;
    mbedtls_sha1_init(&c);
    mbedtls_sha1_starts(&c);
    std::vector<char> buf(1 << 20);
    for (uint64_t left = size - 32; left;) {
        const size_t n = (size_t)std::min<uint64_t>(buf.size(), left);
        if (!f.read(buf.data(), (std::streamsize)n)) { mbedtls_sha1_free(&c); return {}; }
        mbedtls_sha1_update(&c, (const unsigned char*)buf.data(), n);
        left -= n;
    }
    uint8_t h[20], tail[32];
    mbedtls_sha1_finish(&c, h);
    mbedtls_sha1_free(&c);
    if (!f.read((char*)tail, sizeof tail) || std::memcmp(tail, h, 20) != 0) return {};   /* the package's own digest disagrees */
    return hex(h, sizeof h);
}

std::filesystem::path download_update(Http& http, const UpdatePackage& p, const std::filesystem::path& dir, Progress& progress)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string name = p.file_name();
    if (name.empty() || name.find("..") != std::string::npos || name.find('\\') != std::string::npos)
        throw Error("odd package name in the update list: " + name);
    const std::filesystem::path out = dir / name;
    if (std::filesystem::exists(out, ec) && (!p.size || std::filesystem::file_size(out, ec) == p.size) &&
        package_sha1(out) == p.sha1)
        return out;   /* already here and right */
    const std::filesystem::path part = out.string() + ".part";
    progress.stage("Downloading update " + p.version, p.size);
    {
        std::ofstream f(part, std::ios::binary | std::ios::trunc);
        if (!f) throw Error("cannot create " + part.string());
        uint64_t got = 0;
        http.get(p.url, [](uint64_t) {}, [&](const uint8_t* d, size_t n) {
            f.write((const char*)d, (std::streamsize)n);
            if (!f) throw Error("cannot write " + part.string());
            got += n;
            progress.advance(n);
        }, progress);
        f.close();
        if (p.size && got != p.size) throw Error("update " + p.version + " downloaded short (" + std::to_string(got) + " of " + std::to_string(p.size) + " bytes)");
    }
    if (package_sha1(part) != p.sha1) throw Error("update " + p.version + " downloaded damaged (its SHA-1 does not match the list)");
    std::filesystem::rename(part, out, ec);
    if (ec) throw Error("cannot rename " + part.string());
    return out;
}

std::vector<std::filesystem::path> download_updates(Http& http, const std::filesystem::path& dir, Progress& progress)
{
    const std::vector<UpdatePackage> list = fetch_update_list(http, progress);
    for (const char* v : kUpdateChain)
        if (std::none_of(list.begin(), list.end(), [&](const UpdatePackage& p) { return p.version == v; }))
            throw Error(std::string("Sony's update list has no ") + v + " for this game");
    std::vector<std::filesystem::path> paths;
    for (const UpdatePackage& p : list)
        if (std::any_of(std::begin(kUpdateChain), std::end(kUpdateChain), [&](const char* v) { return p.version == v; }))
            paths.push_back(download_update(http, p, dir, progress));
    return paths;
}

}  // namespace hdfury::setup
