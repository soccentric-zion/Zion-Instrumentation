// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SOCCENTRIC
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under AGPL-3.0-only; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall SOCCENTRIC be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file test/support/test_tls.h
 * @brief Test certificates made at run time, and a small HTTPS file server with faults.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <arpa/inet.h>
#include <netinet/in.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace instr_test
{

/// @brief A certificate and its key, PEM.
struct PemPair
{
    std::string cert;
    std::string key;
};

/// @brief A throwaway CA. Keys exist only in this process.
class TestCa
{
  public:
    explicit TestCa(const std::string& name = "Test CA") : key_(EVP_EC_gen("P-256")), cert_(X509_new())
    {
        fill(cert_, key_, name, -86400, 86400);
        X509_set_issuer_name(cert_, X509_get_subject_name(cert_));
        extension(cert_, NID_basic_constraints, "critical,CA:TRUE");
        extension(cert_, NID_key_usage, "critical,keyCertSign,cRLSign");
        X509_sign(cert_, key_, EVP_sha256());
    }
    ~TestCa()
    {
        X509_free(cert_);
        EVP_PKEY_free(key_);
    }
    TestCa(const TestCa&) = delete;
    TestCa& operator=(const TestCa&) = delete;

    std::string pem() const
    {
        return cert_pem(cert_);
    }
    /// @brief Issue a server certificate.
    /// @param san Subject alternative names, OpenSSL syntax.
    /// @param from_s Start of validity, seconds from now.
    /// @param to_s End of validity, seconds from now.
    PemPair issue(const std::string& san = "DNS:localhost,IP:127.0.0.1", long from_s = -3600, long to_s = 86400) const
    {
        EVP_PKEY* key = EVP_EC_gen("P-256");
        X509* cert = X509_new();
        fill(cert, key, "server", from_s, to_s);
        X509_set_issuer_name(cert, X509_get_subject_name(cert_));
        extension(cert, NID_subject_alt_name, san);
        X509_sign(cert, key_, EVP_sha256());
        PemPair p;
        p.cert = cert_pem(cert);
        BIO* b = BIO_new(BIO_s_mem());
        PEM_write_bio_PrivateKey(b, key, nullptr, nullptr, 0, nullptr, nullptr);
        p.key = drain(b);
        X509_free(cert);
        EVP_PKEY_free(key);
        return p;
    }

  private:
    static void fill(X509* c, EVP_PKEY* key, const std::string& cn, long from_s, long to_s)
    {
        static std::atomic<long> serial{1};
        X509_set_version(c, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(c), serial++);
        X509_gmtime_adj(X509_getm_notBefore(c), from_s);
        X509_gmtime_adj(X509_getm_notAfter(c), to_s);
        X509_set_pubkey(c, key);
        X509_NAME_add_entry_by_txt(X509_get_subject_name(c), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
    }
    static void extension(X509* c, int nid, const std::string& value)
    {
        X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, nullptr, nid, value.c_str());
        if (!e) throw std::runtime_error("bad extension " + value);
        X509_add_ext(c, e, -1);
        X509_EXTENSION_free(e);
    }
    static std::string cert_pem(X509* c)
    {
        BIO* b = BIO_new(BIO_s_mem());
        PEM_write_bio_X509(b, c);
        return drain(b);
    }
    static std::string drain(BIO* b)
    {
        char* p = nullptr;
        const long n = BIO_get_mem_data(b, &p);
        std::string s(p, size_t(n));
        BIO_free(b);
        return s;
    }

    EVP_PKEY* key_;
    X509* cert_;
};

/// @brief HTTPS server on 127.0.0.1: GET with ranges, PUT, and injected faults.
class HttpsServer
{
  public:
    explicit HttpsServer(const PemPair& id) : ctx_(SSL_CTX_new(TLS_server_method()))
    {
        BIO* cb = BIO_new_mem_buf(id.cert.data(), int(id.cert.size()));
        X509* cert = PEM_read_bio_X509(cb, nullptr, nullptr, nullptr);
        BIO* kb = BIO_new_mem_buf(id.key.data(), int(id.key.size()));
        EVP_PKEY* key = PEM_read_bio_PrivateKey(kb, nullptr, nullptr, nullptr);
        SSL_CTX_use_certificate(ctx_, cert);
        SSL_CTX_use_PrivateKey(ctx_, key);
        X509_free(cert);
        EVP_PKEY_free(key);
        BIO_free(cb);
        BIO_free(kb);
        listen_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(listen_, 8) != 0) throw std::runtime_error("listen");
        socklen_t len = sizeof(a);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~HttpsServer()
    {
        stop_ = true;
        ::shutdown(listen_, SHUT_RDWR);
        thread_.join();
        ::close(listen_);
        SSL_CTX_free(ctx_);
    }
    HttpsServer(const HttpsServer&) = delete;
    HttpsServer& operator=(const HttpsServer&) = delete;

    std::string url(const std::string& path) const
    {
        return "https://127.0.0.1:" + std::to_string(port_) + path;
    }
    int port() const
    {
        return port_;
    }
    void put(const std::string& path, const std::string& body)
    {
        std::lock_guard<std::mutex> lk(mu_);
        files_[path] = body;
    }
    std::string get(const std::string& path)
    {
        std::lock_guard<std::mutex> lk(mu_);
        return files_[path];
    }
    /// @brief Range header of each request so far ("" when none).
    std::vector<std::string> ranges()
    {
        std::lock_guard<std::mutex> lk(mu_);
        return ranges_;
    }

    std::atomic<int> cut_responses{0};       ///< Drop the connection halfway through this many replies.
    std::atomic<int> fail_requests{0};       ///< Answer this many requests with 503.
    std::atomic<bool> ignore_ranges{false};  ///< Behave like a server without range support.
    std::atomic<int> requests{0};            ///< Requests seen.

  private:
    void serve()
    {
        while (!stop_)
        {
            const int fd = ::accept(listen_, nullptr, nullptr);
            if (fd < 0) continue;
            SSL* ssl = SSL_new(ctx_);
            SSL_set_fd(ssl, fd);
            if (SSL_accept(ssl) == 1) handle(ssl);
            SSL_free(ssl);
            ::close(fd);
        }
    }
    static void send(SSL* ssl, const std::string& s)
    {
        if (!s.empty()) SSL_write(ssl, s.data(), int(s.size()));
    }
    void handle(SSL* ssl)
    {
        std::string in;
        char buf[16384];
        size_t head;
        while ((head = in.find("\r\n\r\n")) == std::string::npos)
        {
            const int n = SSL_read(ssl, buf, sizeof(buf));
            if (n <= 0) return;
            in.append(buf, size_t(n));
        }
        ++requests;
        const std::string method = in.substr(0, in.find(' '));
        const size_t p = method.size() + 1;
        const std::string path = in.substr(p, in.find(' ', p) - p);
        auto header = [&](const std::string& name) {
            const size_t at = in.find("\r\n" + name + ": ");
            if (at == std::string::npos || at > head) return std::string();
            const size_t v = at + name.size() + 4;
            return in.substr(v, in.find("\r\n", v) - v);
        };
        const std::string range = header("Range");
        {
            std::lock_guard<std::mutex> lk(mu_);
            ranges_.push_back(range);
        }
        if (fail_requests > 0)
        {
            --fail_requests;
            send(ssl, "HTTP/1.1 503 Busy\r\nContent-Length: 4\r\nConnection: close\r\n\r\nbusy");
            return;
        }
        if (method == "PUT")
        {
            // Like a presigned address, which does not cover this header.
            if (!header("Content-Type").empty())
            {
                send(ssl, "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            const size_t want = std::stoul(header("Content-Length"));
            std::string body = in.substr(head + 4);
            while (body.size() < want)
            {
                const int n = SSL_read(ssl, buf, sizeof(buf));
                if (n <= 0) return;
                body.append(buf, size_t(n));
                if (cut_responses > 0 && body.size() > want / 2)
                {
                    --cut_responses;
                    return;
                }
            }
            put(path, body);
            send(ssl, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            SSL_shutdown(ssl);
            return;
        }
        std::string body;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = files_.find(path);
            if (it == files_.end())
            {
                send(ssl, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            body = it->second;
        }
        std::string status = "200 OK", extra;
        if (!range.empty() && !ignore_ranges)
        {
            const size_t from = std::stoul(range.substr(6));
            if (from >= body.size())
            {
                send(ssl, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                return;
            }
            extra = "Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(body.size() - 1) + "/" + std::to_string(body.size()) + "\r\n";
            body = body.substr(from);
            status = "206 Partial Content";
        }
        send(ssl, "HTTP/1.1 " + status + "\r\n" + extra + "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n");
        if (cut_responses > 0)
        {
            --cut_responses;
            send(ssl, body.substr(0, body.size() / 2));
            return;
        }
        send(ssl, body);
        SSL_shutdown(ssl);
    }

    SSL_CTX* ctx_;
    int listen_ = -1;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::mutex mu_;
    std::map<std::string, std::string> files_;
    std::vector<std::string> ranges_;
    std::thread thread_;
};

} // namespace instr_test
