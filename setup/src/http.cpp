// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The built-in HTTP client (http.h): HTTP/1.1 GET over mbedTLS's sockets,
 * TLS for https://. Trust: Sony's root only (embedded at build time from
 * setup/certs/scei-dnas-root-05.pem), the host name checked against the
 * server's certificate. That chain is signed with SHA-1 (2048-bit RSA), which
 * mbedTLS's default profile refuses, so the profile here allows SHA-1 -- for
 * this one trust anchor, the only one configured.
 */
#include "hdfury/setup/http.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

namespace hdfury::setup {
namespace {

const char kSonyRoot[] =
#include "sony_root.inc"
    ;

constexpr uint32_t kTimeoutMs = 30000;

std::string mbed_err(int rc)
{
    char b[160];
    mbedtls_strerror(rc, b, sizeof b);
    return b;
}

struct Url {
    bool tls = false;
    std::string host, port, path;
};

Url parse_url(const std::string& u)
{
    Url r;
    size_t p;
    if (u.rfind("https://", 0) == 0) { r.tls = true; p = 8; }
    else if (u.rfind("http://", 0) == 0) { p = 7; }
    else throw Error("not an http(s) URL: " + u);
    const size_t slash = u.find('/', p);
    const std::string hostport = u.substr(p, slash == std::string::npos ? std::string::npos : slash - p);
    r.path = slash == std::string::npos ? "/" : u.substr(slash);
    const size_t colon = hostport.find(':');
    r.host = hostport.substr(0, colon);
    r.port = colon == std::string::npos ? (r.tls ? "443" : "80") : hostport.substr(colon + 1);
    if (r.host.empty()) throw Error("no host in URL: " + u);
    return r;
}

/* One connection: plain or TLS, read/write all-or-throw. */
class Conn {
public:
    Conn(const Url& url) : tls_(url.tls)
    {
        mbedtls_net_init(&net_);
        if (const int rc = mbedtls_net_connect(&net_, url.host.c_str(), url.port.c_str(), MBEDTLS_NET_PROTO_TCP))
            throw Error("cannot connect to " + url.host + " (" + mbed_err(rc) + ")");
        if (!tls_) return;
        static std::once_flag psa;   /* TLS 1.3 needs PSA crypto ready */
        std::call_once(psa, [] { psa_crypto_init(); });
        mbedtls_ssl_init(&ssl_);
        mbedtls_ssl_config_init(&conf_);
        mbedtls_x509_crt_init(&ca_);
        mbedtls_entropy_init(&entropy_);
        mbedtls_ctr_drbg_init(&drbg_);
        live_ = true;
        int rc = mbedtls_ctr_drbg_seed(&drbg_, mbedtls_entropy_func, &entropy_, (const unsigned char*)"hdfury-setup", 12);
        if (!rc) rc = mbedtls_x509_crt_parse(&ca_, (const unsigned char*)kSonyRoot, sizeof kSonyRoot);
        if (!rc) rc = mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
        if (rc) throw Error("TLS setup failed (" + mbed_err(rc) + ")");
        static const mbedtls_x509_crt_profile profile = {
            MBEDTLS_X509_ID_FLAG(MBEDTLS_MD_SHA1) | MBEDTLS_X509_ID_FLAG(MBEDTLS_MD_SHA256) |
                MBEDTLS_X509_ID_FLAG(MBEDTLS_MD_SHA384) | MBEDTLS_X509_ID_FLAG(MBEDTLS_MD_SHA512),
            0xFFFFFFF, 0xFFFFFFF, 2048 };
        mbedtls_ssl_conf_cert_profile(&conf_, &profile);
        mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf_, &ca_, nullptr);
        mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &drbg_);
        mbedtls_ssl_conf_read_timeout(&conf_, kTimeoutMs);
        if ((rc = mbedtls_ssl_setup(&ssl_, &conf_)) || (rc = mbedtls_ssl_set_hostname(&ssl_, url.host.c_str())))
            throw Error("TLS setup failed (" + mbed_err(rc) + ")");
        mbedtls_ssl_set_bio(&ssl_, &net_, mbedtls_net_send, nullptr, mbedtls_net_recv_timeout);
        while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
            if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            const uint32_t flags = mbedtls_ssl_get_verify_result(&ssl_);
            if (flags) {
                char why[256];
                mbedtls_x509_crt_verify_info(why, sizeof why, "", flags);
                throw Error("the server's certificate for " + url.host + " was refused: " + why);
            }
            throw Error("TLS handshake with " + url.host + " failed (" + mbed_err(rc) + ")");
        }
    }
    ~Conn()
    {
        if (live_) {
            mbedtls_ssl_close_notify(&ssl_);
            mbedtls_ssl_free(&ssl_);
            mbedtls_ssl_config_free(&conf_);
            mbedtls_x509_crt_free(&ca_);
            mbedtls_ctr_drbg_free(&drbg_);
            mbedtls_entropy_free(&entropy_);
        }
        mbedtls_net_free(&net_);
    }
    void write(const std::string& s)
    {
        for (size_t done = 0; done < s.size();) {
            const unsigned char* p = (const unsigned char*)s.data() + done;
            const int n = tls_ ? mbedtls_ssl_write(&ssl_, p, s.size() - done) : mbedtls_net_send(&net_, p, s.size() - done);
            if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (n <= 0) throw Error("sending the request failed (" + mbed_err(n) + ")");
            done += (size_t)n;
        }
    }
    /* up to n bytes; 0 at the end of the stream */
    size_t read(uint8_t* p, size_t n)
    {
        for (;;) {
            const int r = tls_ ? mbedtls_ssl_read(&ssl_, p, n) : mbedtls_net_recv_timeout(&net_, p, n, kTimeoutMs);
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
            if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == 0) return 0;
            if (r == MBEDTLS_ERR_SSL_TIMEOUT) throw Error("the download timed out");
            if (r < 0) throw Error("receiving failed (" + mbed_err(r) + ")");
            return (size_t)r;
        }
    }

private:
    bool tls_, live_ = false;
    mbedtls_net_context net_;
    mbedtls_ssl_context ssl_;
    mbedtls_ssl_config conf_;
    mbedtls_x509_crt ca_;
    mbedtls_entropy_context entropy_;
    mbedtls_ctr_drbg_context drbg_;
};

/* A buffered reader over a connection: header lines, then the body. */
class Reader {
public:
    explicit Reader(Conn& c) : c_(c) {}
    bool fill()
    {
        if (pos_ < buf_.size()) return true;
        buf_.resize(64 << 10);
        const size_t n = c_.read(buf_.data(), buf_.size());
        buf_.resize(n);
        pos_ = 0;
        return n > 0;
    }
    std::string line()
    {
        std::string s;
        for (;;) {
            if (!fill()) throw Error("the connection closed in the middle of a response");
            const uint8_t ch = buf_[pos_++];
            if (ch == '\n') break;
            if (ch != '\r') s += (char)ch;
            if (s.size() > 16384) throw Error("response header too long");
        }
        return s;
    }
    /* up to n bytes of what is buffered or arrives next; 0 at the end */
    size_t some(uint8_t* dst, size_t n)
    {
        if (!fill()) return 0;
        const size_t k = std::min(n, buf_.size() - pos_);
        std::memcpy(dst, buf_.data() + pos_, k);
        pos_ += k;
        return k;
    }

private:
    Conn& c_;
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
};

std::string lower(std::string s)
{
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

class BuiltinHttp final : public Http {
public:
    void get(const std::string& url_in, const std::function<void(uint64_t)>& on_length,
             const std::function<void(const uint8_t*, size_t)>& sink, Progress& progress) override
    {
        std::string url = url_in;
        for (int hop = 0; hop < 6; hop++) {
            const Url u = parse_url(url);
            Conn c(u);
            c.write("GET " + u.path + " HTTP/1.1\r\nHost: " + u.host + "\r\nUser-Agent: hdfury-setup\r\nAccept: */*\r\n"
                    "Connection: close\r\n\r\n");
            Reader r(c);
            const std::string status = r.line();
            int code = 0;
            if (status.rfind("HTTP/1.", 0) != 0 || std::sscanf(status.c_str() + 8, "%d", &code) != 1)
                throw Error("not an HTTP response from " + u.host);
            int64_t length = -1;
            bool chunked = false;
            std::string location;
            for (std::string h; !(h = r.line()).empty();) {
                const size_t colon = h.find(':');
                if (colon == std::string::npos) continue;
                const std::string k = lower(h.substr(0, colon));
                std::string v = h.substr(colon + 1);
                v.erase(0, v.find_first_not_of(" \t"));
                if (k == "content-length") length = std::stoll(v);
                else if (k == "transfer-encoding" && lower(v).find("chunked") != std::string::npos) chunked = true;
                else if (k == "location") location = v;
            }
            if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
                if (location.empty()) throw Error("a redirect with nowhere to go, from " + u.host);
                if (location.rfind("http", 0) != 0) location = (u.tls ? "https://" : "http://") + u.host + (location[0] == '/' ? "" : "/") + location;
                url = location;
                continue;
            }
            if (code != 200) throw Error("the server said " + std::to_string(code) + " for " + url);
            if (length >= 0 && !chunked) on_length((uint64_t)length);
            std::vector<uint8_t> chunk(256 << 10);
            auto take = [&](uint64_t n) {   /* n bytes of body (or to the end, n = ~0) */
                uint64_t got = 0;
                while (got < n) {
                    if (progress.cancelled()) throw Error("cancelled");
                    const size_t k = r.some(chunk.data(), (size_t)std::min<uint64_t>(chunk.size(), n - got));
                    if (!k) {
                        if (n == ~0ull) return;
                        throw Error("the download from " + u.host + " stopped short");
                    }
                    sink(chunk.data(), k);
                    got += k;
                }
            };
            if (chunked) {
                for (;;) {
                    const uint64_t n = std::stoull(r.line(), nullptr, 16);
                    if (!n) break;
                    take(n);
                    r.line();   /* the CRLF after each chunk */
                }
            } else {
                take(length >= 0 ? (uint64_t)length : ~0ull);
            }
            return;
        }
        throw Error("too many redirects for " + url_in);
    }
};

}  // namespace

std::unique_ptr<Http> make_http() { return std::make_unique<BuiltinHttp>(); }

}  // namespace hdfury::setup
