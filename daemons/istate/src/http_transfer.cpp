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
 * @file daemons/istate/src/http_transfer.cpp
 * @brief HTTPS file transfers for HQ commands (libcurl).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/http_transfer.h"

#include <curl/curl.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#include "instr/common/backoff.h"
#include "instr/common/crypto.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{

/// @brief Owned file descriptor.
struct Fd
{
    int fd = -1;
    explicit Fd(int f) : fd(f)
    {
    }
    ~Fd()
    {
        if (fd >= 0) ::close(fd);
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};

/// @brief State shared with the libcurl callbacks of one attempt.
struct Attempt
{
    CURL* curl = nullptr;
    int fd = -1;
    uint64_t offset = 0;                          ///< Where this attempt started.
    uint64_t done = 0;                            ///< Bytes of the file complete so far.
    uint64_t total = 0;                           ///< Known size, 0 if not.
    uint64_t limit = 0;                           ///< Never write past this.
    const HttpTransfer::Progress* progress = nullptr;
    bool body_checked = false;                    ///< Status looked at before the first byte.
    bool cancelled = false;
    Error error;                                  ///< Local failure, more precise than curl's.
};

Error io_error(const std::string& what, const std::string& path)
{
    return Error::make(Errc::Io, what + ": " + std::strerror(errno), path);
}

size_t on_body(char* data, size_t size, size_t n, void* user)
{
    auto* a = static_cast<Attempt*>(user);
    const size_t len = size * n;
    if (!a->body_checked)
    {
        long status = 0;
        curl_easy_getinfo(a->curl, CURLINFO_RESPONSE_CODE, &status);
        if (status != 200 && status != 206) return len; // an error page, not the file
        if (status == 200 && a->offset > 0)
        {
            // The server ignored the range and is sending the whole file.
            if (::ftruncate(a->fd, 0) != 0 || ::lseek(a->fd, 0, SEEK_SET) != 0)
            {
                a->error = io_error("cannot restart partial file", "download");
                return 0;
            }
            a->offset = a->done = 0;
        }
        a->body_checked = true;
    }
    if (a->done + len > a->limit)
    {
        a->error = Error::make(Errc::InvalidArgument, "server sent more than the expected " + std::to_string(a->limit) + " bytes", "download");
        return 0;
    }
    size_t off = 0;
    while (off < len)
    {
        const ssize_t w = ::write(a->fd, data + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0)
        {
            a->error = io_error("write failed", "download");
            return 0;
        }
        off += size_t(w);
        a->done += uint64_t(w);
    }
    return len;
}

size_t on_read(char* data, size_t size, size_t n, void* user)
{
    auto* a = static_cast<Attempt*>(user);
    ssize_t r;
    do {
        r = ::read(a->fd, data, size * n);
    } while (r < 0 && errno == EINTR);
    if (r < 0)
    {
        a->error = io_error("read failed", "upload");
        return CURL_READFUNC_ABORT;
    }
    a->done += uint64_t(r);
    return size_t(r);
}

size_t discard(char*, size_t size, size_t n, void*)
{
    return size * n;
}

int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    auto* a = static_cast<Attempt*>(user);
    if (*a->progress && !(*a->progress)(a->done, a->total))
    {
        a->cancelled = true;
        return 1;
    }
    return 0;
}

/// @brief True when trying again may help.
bool transient(CURLcode rc, long status)
{
    if (rc == CURLE_OK) return status >= 500 || status == 408 || status == 429;
    switch (rc)
    {
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_URL_MALFORMAT:
    case CURLE_TOO_MANY_REDIRECTS: return false;
    default: return true;
    }
}

Errc status_code(long status)
{
    return status == 404 || status == 410 ? Errc::NotFound : Errc::Unavailable;
}

/// @brief Wait before the next try, giving the caller a chance to cancel.
bool wait_retry(double seconds, const HttpTransfer::Progress& progress, uint64_t done, uint64_t total)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < until)
    {
        if (progress && !progress(done, total)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return true;
}

using CurlHandle = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

/// @brief Options common to both directions. The URL carries a signature, so it never goes into an error or a log.
CurlHandle make_handle(const TransferOptions& opts, const std::string& url, Attempt* a, char* errbuf)
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    CurlHandle h(curl_easy_init(), &curl_easy_cleanup);
    if (!h) return h;
    CURL* c = h.get();
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_SSLVERSION, long(CURL_SSLVERSION_TLSv1_2));
    if (opts.ca_pem.empty()) { curl_easy_setopt(c, CURLOPT_CAINFO, opts.ca_file.c_str()); }
    else
    {
        // Private storage usually shares HQ's private CA, public storage does
        // not: trust both here. HQ itself is only trusted by the pairing CA.
        std::string bundle = opts.ca_pem + "\n";
        if (FILE* f = std::fopen(opts.ca_file.c_str(), "re"))
        {
            char buf[16384];
            size_t n;
            while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) bundle.append(buf, n);
            std::fclose(f);
        }
        struct curl_blob blob;
        blob.data = const_cast<char*>(bundle.data());
        blob.len = bundle.size();
        blob.flags = CURL_BLOB_COPY;
        curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    }
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, opts.connect_timeout_s);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, opts.stall_timeout_s);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, a);
    a->curl = c;
    return h;
}

/// @brief Outcome of one attempt as an Error, and whether to try again.
Error attempt_error(const Attempt& a, CURLcode rc, long status, const char* errbuf, const char* what, bool* retry)
{
    *retry = false;
    if (a.cancelled) return Error::make(Errc::Busy, "cancelled", what);
    if (!a.error.ok()) return a.error;
    *retry = transient(rc, status);
    if (rc != CURLE_OK) return Error::make(Errc::Unavailable, errbuf[0] ? errbuf : curl_easy_strerror(rc), what);
    return Error::make(status_code(status), "server answered HTTP " + std::to_string(status), what);
}

std::string parent_dir(const std::string& path)
{
    const size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? "." : pos == 0 ? "/" : path.substr(0, pos);
}

bool is_https(const std::string& url)
{
    return url.compare(0, 8, "https://") == 0;
}

} // namespace

/// @brief Construct a client.
HttpTransfer::HttpTransfer(TransferOptions opts) : opts_(std::move(opts))
{
}

/// @brief Fetch a file to disk, resuming a partial one.
Error HttpTransfer::download(const DownloadRequest& req, const Progress& progress) const
{
    if (!is_https(req.url)) return Error::make(Errc::InvalidArgument, "only https downloads are allowed", "download");
    const uint64_t limit = req.size_bytes ? req.size_bytes : req.max_bytes;
    if (limit == 0) return Error::make(Errc::InvalidArgument, "a size or a limit is required", "download");
    std::string want = req.sha256;
    for (char& ch : want) ch = char(std::tolower(static_cast<unsigned char>(ch)));

    const std::string part = req.dest + ".part";
    Fd out(::open(part.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (out.fd < 0) return io_error("cannot open", part);
    struct stat st;
    if (::fstat(out.fd, &st) != 0) return io_error("cannot stat", part);
    uint64_t have = uint64_t(st.st_size);
    if (have > limit || (have > 0 && want.empty()))
    {
        if (::ftruncate(out.fd, 0) != 0) return io_error("cannot truncate", part);
        have = 0;
    }
    if (req.size_bytes)
    {
        struct statvfs vfs;
        if (::fstatvfs(out.fd, &vfs) == 0 && uint64_t(vfs.f_bavail) * vfs.f_frsize < req.size_bytes - have) return Error::make(Errc::BudgetExceeded, "not enough free space for " + std::to_string(req.size_bytes) + " bytes", req.dest);
    }

    JitteredBackoff backoff(opts_.backoff_base_s, opts_.backoff_max_s);
    bool resumed = have > 0;
    for (int tries = 0;;)
    {
        if (!(req.size_bytes && have == req.size_bytes))
        {
            char errbuf[CURL_ERROR_SIZE] = "";
            Attempt a;
            a.fd = out.fd;
            a.offset = a.done = have;
            a.total = req.size_bytes;
            a.limit = limit;
            a.progress = &progress;
            if (::lseek(out.fd, off_t(have), SEEK_SET) < 0) return io_error("cannot seek", part);
            CurlHandle h = make_handle(opts_, req.url, &a, errbuf);
            if (!h) return Error::make(Errc::Internal, "libcurl unavailable", "download");
            curl_easy_setopt(h.get(), CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(h.get(), CURLOPT_MAXREDIRS, 3L);
            if (opts_.max_download_bytes_per_s > 0) curl_easy_setopt(h.get(), CURLOPT_MAX_RECV_SPEED_LARGE, curl_off_t(opts_.max_download_bytes_per_s));
            curl_easy_setopt(h.get(), CURLOPT_WRITEFUNCTION, on_body);
            curl_easy_setopt(h.get(), CURLOPT_WRITEDATA, &a);
            // A range header rather than RESUME_FROM: libcurl treats a server
            // without range support as an error, here it means "start again".
            std::string range = std::to_string(have) + "-";
            if (have > 0) curl_easy_setopt(h.get(), CURLOPT_RANGE, range.c_str());
            const CURLcode rc = curl_easy_perform(h.get());
            long status = 0;
            curl_easy_getinfo(h.get(), CURLINFO_RESPONSE_CODE, &status);
            const uint64_t before = have;
            have = a.done;
            if (rc != CURLE_OK || (status != 200 && status != 206) || (req.size_bytes && have < req.size_bytes))
            {
                bool retry = false;
                Error e;
                if (rc == CURLE_OK && (status == 200 || status == 206))
                {
                    e = Error::make(Errc::Unavailable, "server sent " + std::to_string(have) + " of " + std::to_string(req.size_bytes) + " bytes", "download");
                    retry = true;
                }
                else { e = attempt_error(a, rc, status, errbuf, "download", &retry); }
                if (status == 416 && have > 0)
                {
                    // The partial file does not fit what the server has now.
                    if (::ftruncate(out.fd, 0) != 0) return io_error("cannot truncate", part);
                    have = 0;
                    retry = true;
                }
                if (rc != CURLE_OK && have > before)
                {
                    tries = 0; // it is moving, however slowly
                    backoff.reset();
                }
                if (!retry || ++tries >= opts_.attempts) return e;
                if (!wait_retry(backoff.next(), progress, have, req.size_bytes)) return Error::make(Errc::Busy, "cancelled", "download");
                continue;
            }
        }
        if (::fsync(out.fd) != 0) return io_error("cannot flush", part);
        if (!want.empty())
        {
            auto sum = sha256_file(part);
            if (!sum.ok()) return sum.error;
            if (*sum != want)
            {
                if (::ftruncate(out.fd, 0) != 0) return io_error("cannot truncate", part);
                have = 0;
                if (resumed)
                {
                    resumed = false; // the old part may have been another file: once more from the start
                    continue;
                }
                ::unlink(part.c_str());
                return Error::make(Errc::SignatureInvalid, "SHA-256 does not match", "download");
            }
        }
        if (::rename(part.c_str(), req.dest.c_str()) != 0) return io_error("cannot rename", part);
        Fd dir(::open(parent_dir(req.dest).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dir.fd >= 0) ::fsync(dir.fd);
        return Error::none();
    }
}

/// @brief PUT a file to a signed URL.
Error HttpTransfer::upload(const std::string& url, const std::string& path, const Progress& progress) const
{
    if (!is_https(url)) return Error::make(Errc::InvalidArgument, "only https uploads are allowed", "upload");
    Fd in(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (in.fd < 0) return io_error("cannot open", path);
    struct stat st;
    if (::fstat(in.fd, &st) != 0) return io_error("cannot stat", path);
    if (!S_ISREG(st.st_mode)) return Error::make(Errc::InvalidArgument, "not a regular file", path);

    JitteredBackoff backoff(opts_.backoff_base_s, opts_.backoff_max_s);
    for (int tries = 1;; ++tries)
    {
        // A signed PUT cannot be continued part-way: each try sends it all.
        if (::lseek(in.fd, 0, SEEK_SET) != 0) return io_error("cannot seek", path);
        char errbuf[CURL_ERROR_SIZE] = "";
        Attempt a;
        a.fd = in.fd;
        a.total = uint64_t(st.st_size);
        a.progress = &progress;
        CurlHandle h = make_handle(opts_, url, &a, errbuf);
        if (!h) return Error::make(Errc::Internal, "libcurl unavailable", "upload");
        // Presigned addresses cover the headers: storage refuses one it was not told of.
        std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(curl_slist_append(curl_slist_append(nullptr, "Expect:"), "Content-Type:"), &curl_slist_free_all);
        curl_easy_setopt(h.get(), CURLOPT_HTTPHEADER, headers.get());
        curl_easy_setopt(h.get(), CURLOPT_UPLOAD, 1L);
        curl_easy_setopt(h.get(), CURLOPT_INFILESIZE_LARGE, curl_off_t(st.st_size));
        curl_easy_setopt(h.get(), CURLOPT_READFUNCTION, on_read);
        curl_easy_setopt(h.get(), CURLOPT_READDATA, &a);
        curl_easy_setopt(h.get(), CURLOPT_WRITEFUNCTION, discard);
        const CURLcode rc = curl_easy_perform(h.get());
        long status = 0;
        curl_easy_getinfo(h.get(), CURLINFO_RESPONSE_CODE, &status);
        if (rc == CURLE_OK && status >= 200 && status < 300) return Error::none();
        bool retry = false;
        Error e = attempt_error(a, rc, status, errbuf, "upload", &retry);
        if (!retry || tries >= opts_.attempts) return e;
        if (!wait_retry(backoff.next(), progress, 0, a.total)) return Error::make(Errc::Busy, "cancelled", "upload");
    }
}

/// @brief SHA-256 of a file, read in blocks.
Result<std::string> sha256_file(const std::string& path)
{
    Fd in(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (in.fd < 0) return Result<std::string>::fail(io_error("cannot open", path));
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) return Result<std::string>::fail(Errc::Internal, "SHA-256 unavailable", path);
    char buf[65536];
    ssize_t n;
    while ((n = ::read(in.fd, buf, sizeof(buf))) != 0)
    {
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return Result<std::string>::fail(io_error("read failed", path));
        EVP_DigestUpdate(ctx.get(), buf, size_t(n));
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx.get(), md, &len);
    return Result<std::string>::good(crypto::hex_encode(std::string(reinterpret_cast<const char*>(md), len)));
}

} // namespace istate
} // namespace instr
