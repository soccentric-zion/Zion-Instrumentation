// ============================================================================
//  Zion Instrumentation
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
 * @file daemons/istate/src/hq_link.cpp
 * @brief AgentLink client: pairing, connection upkeep, and at-least-once delivery of the outbox.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_link.h"

#include <curl/curl.h>
#include <openssl/x509_vfy.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>

#include "instr/common/atomic_file.h"
#include "instr/common/backoff.h"
#include "instr/common/crypto.h"
#include "instr/common/json.h"
#include "instr/common/version_gen.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace agent = zionhq::agent;
using Clock = std::chrono::steady_clock;

namespace
{

constexpr size_t kWindowFrames = 256;             ///< Durable frames sent and not yet acked.
constexpr size_t kWindowBytes = 2 * 1024 * 1024;  ///< Their size.
constexpr int64_t kClockStepNs = 1'000'000'000;   ///< A larger jump means the clock was set.

/// @brief Seconds as a clock duration.
Clock::duration seconds(double s)
{
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(s));
}

/// @brief HQ's text without its "code: " prefix.
std::string after_colon(const std::string& s)
{
    const size_t at = s.find(": ");
    return at == std::string::npos ? s : s.substr(at + 2);
}

/// @brief 16 random hex digits, to tell answers to this run from older ones.
std::string random_tag()
{
    uint8_t raw[8] = {};
    (void)crypto::random_bytes(raw, sizeof(raw));
    return crypto::hex_encode(std::string(reinterpret_cast<const char*>(raw), sizeof(raw)));
}

size_t curl_discard(char*, size_t size, size_t n, void*)
{
    return size * n;
}

} // namespace

/// @brief Parse "host", "host:port" or "[v6]:port".
/// @param text User input.
/// @return The endpoint, or InvalidArgument.
Result<HqEndpoint> HqEndpoint::parse(const std::string& text)
{
    using R = Result<HqEndpoint>;
    const auto bad = [&](const char* why) { return R::fail(Errc::InvalidArgument, std::string("not a valid HQ address: ") + why, "endpoint"); };
    HqEndpoint ep;
    std::string port;
    bool has_port = false;
    const bool v6 = !text.empty() && text[0] == '[';
    if (v6)
    {
        const size_t end = text.find(']');
        if (end == std::string::npos) return bad("missing ]");
        ep.host = text.substr(1, end - 1);
        const std::string rest = text.substr(end + 1);
        has_port = !rest.empty();
        if (has_port && rest[0] != ':') return bad("unexpected text after ]");
        if (has_port) port = rest.substr(1);
    }
    else
    {
        const size_t colon = text.find(':');
        has_port = colon != std::string::npos;
        ep.host = text.substr(0, colon);
        if (has_port) port = text.substr(colon + 1);
    }
    if (ep.host.empty() || ep.host.size() > 253) return bad("no host name");
    if (ep.host.find_first_not_of(v6 ? "0123456789abcdefABCDEF:." : "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos || ep.host[0] == '-') return bad("use host or host:port, without https://");
    if (has_port)
    {
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return bad("the port is not a number");
        ep.port = std::stoi(port);
        if (ep.port < 1 || ep.port > 65535) return bad("the port is out of range");
    }
    return R::good(ep);
}

/// @brief host:port, with brackets around an IPv6 address.
/// @return The text form.
std::string HqEndpoint::str() const
{
    return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port);
}

/// @brief One open stream.
struct HqLink::Session
{
    uint64_t number = 0;                                    ///< Counts sessions.
    grpc::ClientContext ctx;                                ///< Cancelled to end the stream.
    std::unique_ptr<grpc::ClientReaderWriter<agent::AgentFrame, agent::ServerFrame>> stream; ///< The stream.
    // Guarded by the link's mu_.
    bool greeted = false;                                   ///< HQ acked the first heartbeat.
    Clock::time_point greeted_at;                           ///< When.
    bool ended = false;                                     ///< Reading or writing failed.
    std::deque<agent::AgentFrame> live;                     ///< Not durable, sent first.
    std::deque<std::pair<uint64_t, size_t>> in_flight;      ///< Sent durable frames: seq and size.
    size_t in_flight_bytes = 0;                             ///< Their size.
    Clock::time_point progress = Clock::now();              ///< Last ack, or when the window last became non-empty.
    Clock::time_point heard = Clock::now();                 ///< Last frame from HQ.
    double heartbeat_s = 30;                                ///< Interval HQ asked for.
    Clock::time_point next_heartbeat = Clock::now();        ///< When the next one is due.
};

/// @brief Bind the link and load the stored pairing.
/// @param deps Collaborators.
HqLink::HqLink(Deps deps) : d_(std::move(deps))
{
    if (!d_.build_epoch_s) d_.build_epoch_s = INSTR_BUILD_EPOCH;
    load();
    d_.outbox.set_paired(paired_);
    d_.outbox.set_wake([this] { cv_.notify_all(); });
}

/// @brief Stop and release everything.
HqLink::~HqLink()
{
    stop();
    d_.outbox.set_wake(nullptr);
}

/// @brief Start connecting whenever paired.
void HqLink::start()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

/// @brief Close the stream and stop.
void HqLink::stop()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
        if (session_) session_->ctx.TryCancel();
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

// ---------------- stored state ----------------

/// @brief Read hq-link.yaml.
void HqLink::load()
{
    if (!d_.fs.exists(d_.state_path) && !d_.fs.exists(AtomicFile::backup_path(d_.state_path))) return;
    auto text = AtomicFile::read_protected(d_.fs, d_.state_path);
    auto j = text.ok() ? json_parse(*text) : Result<JValue>::fail(text.error);
    if (!j.ok())
    {
        d_.log.critical("istate", "the HQ pairing cannot be read, pair the device again: " + j.error.str());
        return;
    }
    st_.endpoint = j->get_string("endpoint");
    st_.ca_pem = j->get_string("ca_pem");
    st_.device_id = j->get_string("device_id");
    st_.credential = j->get_string("credential");
    st_.config_revision = std::strtoull(j->get_string("config_revision").c_str(), nullptr, 10);
    st_.last_online_unix_ms = int64_t(j->get_number("last_online_unix_ms"));
    if (auto key = crypto::base64_decode(j->get_string("config_signing_public_key")); key.ok()) st_.signing_key = *key;
    paired_ = !st_.endpoint.empty() && !st_.device_id.empty() && !st_.credential.empty();
}

/// @brief Write hq-link.yaml (JSON is YAML). Call with file_mu_ held.
/// @param st What to write.
/// @return ok(), or the storage error.
Error HqLink::write_file(const Stored& st)
{
    JValue o = JValue::object();
    o.set("endpoint", JValue(st.endpoint));
    o.set("ca_pem", JValue(st.ca_pem));
    o.set("device_id", JValue(st.device_id));
    o.set("credential", JValue(st.credential));
    o.set("config_signing_public_key", JValue(crypto::base64_encode(st.signing_key)));
    // As text: a number would lose digits past 2^53.
    o.set("config_revision", JValue(std::to_string(st.config_revision)));
    o.set("last_online_unix_ms", JValue(double(st.last_online_unix_ms)));
    d_.fs.mkdirs(d_.state_path.substr(0, d_.state_path.rfind('/')));
    return AtomicFile::write_protected(d_.fs, d_.state_path, o.dump() + "\n");
}

/// @brief Store the pairing as it is now. Without one there is nothing to store.
/// @return ok(), or the storage error.
Error HqLink::save()
{
    std::lock_guard<std::mutex> one(file_mu_);
    Stored st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!paired_) return Error::none();
        st = st_;
    }
    return write_file(st);
}

/// @brief Current state.
/// @return The status.
HqLink::Status HqLink::status() const
{
    std::lock_guard<std::mutex> lk(mu_);
    Status s;
    if (!paired_) return s;
    s.state = state_;
    s.endpoint = st_.endpoint;
    s.device_id = st_.device_id;
    s.last_error = last_error_;
    s.last_online_unix_ms = st_.last_online_unix_ms;
    s.config_revision = st_.config_revision;
    return s;
}

/// @brief Device id at HQ.
/// @return The id; empty when not paired.
std::string HqLink::device_id() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return paired_ ? st_.device_id : "";
}

/// @brief CA given at pairing.
/// @return PEM, or empty for the system trust store.
std::string HqLink::ca_pem() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return st_.ca_pem;
}

/// @brief Key that signs configurations.
/// @return 32 raw bytes, or empty.
std::string HqLink::signing_key() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return st_.signing_key;
}

/// @brief Last HQ configuration revision applied.
/// @return The revision, 0 if none.
uint64_t HqLink::config_revision() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return st_.config_revision;
}

/// @brief Remember an applied configuration revision.
/// @param revision The revision.
/// @return ok(), or the storage error.
Error HqLink::set_config_revision(uint64_t revision)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!paired_) return Error::make(Errc::Unavailable, "not paired", "config_revision");
        st_.config_revision = revision;
    }
    return save();
}

/// @brief Best known time.
/// @return Unix time in milliseconds.
int64_t HqLink::now_unix_ms() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return hq_time_known_ ? hq_offset_ms_ + int64_t(d_.ts.mono_ns() / 1'000'000) : d_.ts.wall_ns() / 1'000'000;
}

// ---------------- connecting ----------------

/// @brief True when the wall clock is before this software was built.
/// @param why Receives the reason.
bool HqLink::clock_wrong(std::string* why) const
{
    if (d_.ts.wall_ns() / 1'000'000'000 >= d_.build_epoch_s) return false;
    *why = "the device's clock is wrong: it shows a time before this software was built";
    return true;
}

/// @brief Certificates to trust.
/// @param ca_pem CA from pairing, or empty for the system trust store.
/// @return PEM, or why there is none.
Result<std::string> HqLink::roots(const std::string& ca_pem) const
{
    if (!ca_pem.empty()) return Result<std::string>::good(ca_pem);
    auto r = d_.fs.read(d_.system_ca_file);
    if (!r.ok() || r->find("BEGIN CERTIFICATE") == std::string::npos) return Result<std::string>::fail(Errc::NotFound, "no trusted certificates are installed (" + d_.system_ca_file + ")", "roots");
    return r;
}

/// @brief A channel of its own, so that nothing outlives the attempt.
/// @param endpoint host:port.
/// @param roots Trusted certificates.
std::shared_ptr<grpc::Channel> HqLink::open_channel(const std::string& endpoint, const std::string& roots) const
{
    grpc::SslCredentialsOptions ssl;
    // Always given: with none, gRPC would look at an environment variable.
    ssl.pem_root_certs = roots;
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);
    return grpc::CreateCustomChannel("dns:///" + endpoint, grpc::SslCredentials(ssl), args);
}

/// @brief Connect once more with a client that says what is wrong; gRPC only says "unavailable".
/// @param ep HQ address.
/// @param roots Trusted certificates.
/// @param timeout_s Limit.
/// @return The reason; an empty text when the TLS connection works.
HqLink::Failure HqLink::probe(const HqEndpoint& ep, const std::string& roots, double timeout_s) const
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    Failure f;
    std::unique_ptr<CURL, void (*)(CURL*)> c(curl_easy_init(), curl_easy_cleanup);
    if (!c)
    {
        f.text = "out of memory";
        return f;
    }
    char err[CURL_ERROR_SIZE] = "";
    const std::string url = "https://" + ep.str() + "/";
    curl_blob blob;
    blob.data = const_cast<char*>(roots.data());
    blob.len = roots.size();
    blob.flags = CURL_BLOB_COPY;
    curl_easy_setopt(c.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(c.get(), CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c.get(), CURLOPT_SSLVERSION, long(CURL_SSLVERSION_TLSv1_2));
    curl_easy_setopt(c.get(), CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c.get(), CURLOPT_CAPATH, nullptr);
    curl_easy_setopt(c.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(c.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c.get(), CURLOPT_CONNECTTIMEOUT_MS, long(timeout_s * 1000));
    curl_easy_setopt(c.get(), CURLOPT_WRITEFUNCTION, curl_discard);
    curl_easy_setopt(c.get(), CURLOPT_ERRORBUFFER, err);
    const CURLcode rc = curl_easy_perform(c.get());
    if (rc == CURLE_OK) return f;
    f.text = err[0] ? err : curl_easy_strerror(rc);
    long verify = 0;
    curl_easy_getinfo(c.get(), CURLINFO_SSL_VERIFYRESULT, &verify);
    if (verify == X509_V_ERR_CERT_NOT_YET_VALID)
    {
        f.kind = Failure::Kind::Clock;
        f.text = "the device's clock is wrong: HQ's certificate is not valid yet";
    }
    else if (verify != X509_V_OK || rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE || rc == CURLE_SSL_CONNECT_ERROR || rc == CURLE_SSL_CERTPROBLEM)
        f.kind = Failure::Kind::Tls;
    return f;
}

// ---------------- pairing ----------------

/// @brief Exchange a pairing token for a credential.
/// @param endpoint HQ address.
/// @param token Single-use token.
/// @param ca_pem Private CA; empty = system trust store.
/// @return The outcome.
HqLink::PairResult HqLink::pair(const std::string& endpoint, const std::string& token, const std::string& ca_pem)
{
    std::lock_guard<std::mutex> one(pair_mu_);
    const auto fail = [&](const std::string& code, const std::string& error) {
        d_.log.warning("istate", "pairing with HQ failed (" + code + "): " + error);
        PairResult r;
        r.code = code;
        r.error = error;
        return r;
    };
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (paired_) return fail("already-paired", "the device is already paired with " + st_.endpoint);
    }
    auto ep = HqEndpoint::parse(endpoint);
    if (!ep.ok()) return fail("unreachable", ep.error.message);
    if (token.empty() || token.size() > 4096 || utf8_clean(token) != token) return fail("token-invalid", "this is not a pairing token");
    std::string why;
    if (clock_wrong(&why)) return fail("clock", why);
    if (!ca_pem.empty() && (ca_pem.size() > 256 * 1024 || ca_pem.find("-----BEGIN CERTIFICATE-----") == std::string::npos)) return fail("tls", "the CA is not a PEM certificate");
    auto trust = roots(ca_pem);
    if (!trust.ok()) return fail("tls", trust.error.message);

    const auto deadline = std::chrono::system_clock::now() + std::chrono::milliseconds(int64_t(d_.timing.pair_timeout_s * 1000));
    Failure f = probe(*ep, *trust, d_.timing.pair_timeout_s / 2);
    if (!f.text.empty()) return fail(f.kind == Failure::Kind::Clock ? "clock" : f.kind == Failure::Kind::Tls ? "tls" : "unreachable", f.text);

    auto stub = agent::AgentLink::NewStub(open_channel(ep->str(), *trust));
    grpc::ClientContext ctx;
    ctx.set_deadline(deadline);
    auto stream = stub->Connect(&ctx);
    agent::AgentFrame hello;
    hello.mutable_pairing_handshake()->set_pairing_token(token);
    agent::ServerFrame answer;
    const bool got = stream->Write(hello) && stream->Read(&answer);
    ctx.TryCancel();
    const grpc::Status end = stream->Finish();
    if (!got) return fail("unreachable", "HQ closed the connection: " + utf8_clean(end.error_message()));
    if (!answer.has_pairing_result()) return fail("internal", "HQ sent an unexpected answer");
    const auto& res = answer.pairing_result();
    if (!res.success())
    {
        const std::string text = utf8_clean(after_colon(res.error()));
        const bool used = res.error().rfind("token_used", 0) == 0, expired = res.error().rfind("token_expired", 0) == 0;
        return fail(used ? "token-used" : expired ? "token-expired" : "token-invalid", text.empty() ? "HQ refused the token" : text);
    }
    const std::string& key = res.config_signing_public_key();
    if (res.device_id().empty() || res.credential_token().empty() || (!key.empty() && key.size() != 32)) return fail("internal", "HQ sent an incomplete pairing answer");

    Stored st;
    st.endpoint = ep->str();
    st.ca_pem = ca_pem;
    st.device_id = res.device_id();
    st.credential = res.credential_token();
    st.signing_key = key;
    {
        std::lock_guard<std::mutex> file(file_mu_);
        Error e = write_file(st);
        if (!e.ok()) return fail("internal", "the credential could not be stored: " + e.message);
        std::lock_guard<std::mutex> lk(mu_);
        st_ = st;
        paired_ = true;
        ++generation_;
        state_ = "connecting";
        last_error_.clear();
        hq_time_known_ = false;
    }
    d_.outbox.set_paired(true);
    cv_.notify_all();
    d_.log.info("istate", "paired with HQ at " + ep->str() + " as device " + res.device_id());
    PairResult ok;
    ok.ok = true;
    ok.device_id = res.device_id();
    return ok;
}

/// @brief Disconnect and delete the credential and everything queued for that HQ.
/// @return ok(), NotFound when not paired, or the storage error.
Error HqLink::unpair()
{
    std::lock_guard<std::mutex> one(pair_mu_);
    // Until the pairing is forgotten: a save in between would bring it back.
    std::unique_lock<std::mutex> file(file_mu_);
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!paired_) return Error::make(Errc::NotFound, "the device is not paired", "unpair");
    }
    // The backup first: a crash in between leaves the pairing whole or gone.
    Error first;
    for (const std::string& f : {AtomicFile::backup_path(d_.state_path), AtomicFile::checksum_path(AtomicFile::backup_path(d_.state_path)), d_.state_path, AtomicFile::checksum_path(d_.state_path)})
    {
        if (!d_.fs.exists(f)) continue;
        Error e = d_.fs.remove(f, false);
        if (!e.ok() && first.ok()) first = e;
    }
    if (!first.ok()) return first;
    std::unique_lock<std::mutex> lk(mu_);
    file.unlock();
    paired_ = false;
    st_ = Stored();
    ++generation_;
    last_error_.clear();
    hq_time_known_ = false;
    if (session_) session_->ctx.TryCancel();
    cv_.notify_all();
    // Nothing may read the spool for the old HQ once it starts to change.
    cv_.wait(lk, [&] { return !session_; });
    lk.unlock();
    d_.outbox.set_paired(false);
    d_.log.warning("istate", "unpaired from HQ");
    return d_.outbox.reset();
}

// ---------------- the stream ----------------

/// @brief Wait before the next attempt. Ends early when stopped, re-paired, or when the clock was set.
/// @param seconds_to_wait Longest wait.
/// @return False when the link is stopping.
bool HqLink::wait_retry(double seconds_to_wait)
{
    const auto until = Clock::now() + seconds(seconds_to_wait);
    const int64_t offset = d_.ts.wall_ns() - int64_t(d_.ts.mono_ns());
    std::unique_lock<std::mutex> lk(mu_);
    const uint64_t gen = generation_;
    while (running_ && generation_ == gen && Clock::now() < until)
    {
        cv_.wait_until(lk, std::min(until, Clock::now() + std::chrono::seconds(1)));
        if (std::abs(d_.ts.wall_ns() - int64_t(d_.ts.mono_ns()) - offset) > kClockStepNs) break;
    }
    return running_;
}

/// @brief Link thread: connect, run the session, wait, repeat.
void HqLink::run()
{
    JitteredBackoff backoff(d_.timing.backoff_base_s, d_.timing.backoff_max_s);
    uint64_t seen_generation = 0;
    std::string logged;
    while (true)
    {
        Stored st;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return !running_ || paired_; });
            if (!running_) return;
            if (generation_ != seen_generation) backoff.reset();
            seen_generation = generation_;
            st = st_;
            if (state_ != "rejected") state_ = "connecting";
        }
        Failure f;
        if (clock_wrong(&f.text)) { f.kind = Failure::Kind::Clock; }
        else { f = run_session(st); }
        if (f.was_online) (void)save(); // last_online
        double delay;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (generation_ != seen_generation) continue;
            if (!running_) continue;
            state_ = f.kind == Failure::Kind::Rejected ? "rejected" : "offline";
            const char* prefix = f.kind == Failure::Kind::Clock ? "clock: " : f.kind == Failure::Kind::Tls ? "tls: " : "";
            last_error_ = prefix + f.text;
            if (f.stable) backoff.reset();
            delay = f.kind == Failure::Kind::Rejected ? d_.timing.rejected_retry_s : backoff.next();
            if (logged != last_error_ || f.was_online) d_.log.warning("istate", "HQ link down: " + last_error_);
            logged = last_error_;
        }
        if (f.was_online) d_.outbox.flush();
        if (!wait_retry(delay)) return;
    }
}

/// @brief One connection, from TLS to the end of the stream.
/// @param st Pairing to use.
/// @return Why it ended.
HqLink::Failure HqLink::run_session(const Stored& st)
{
    Failure f;
    auto ep = HqEndpoint::parse(st.endpoint);
    auto trust = roots(st.ca_pem);
    if (!ep.ok() || !trust.ok())
    {
        f.kind = Failure::Kind::Tls;
        f.text = ep.ok() ? trust.error.message : ep.error.message;
        return f;
    }
    auto channel = open_channel(st.endpoint, *trust);
    auto state = channel->GetState(true);
    const auto connect_by = Clock::now() + seconds(d_.timing.connect_timeout_s);
    while (state != GRPC_CHANNEL_READY && state != GRPC_CHANNEL_TRANSIENT_FAILURE && Clock::now() < connect_by)
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!running_ || !paired_) return f;
        }
        channel->WaitForStateChange(state, std::chrono::system_clock::now() + std::chrono::milliseconds(200));
        state = channel->GetState(true);
    }
    if (state != GRPC_CHANNEL_READY)
    {
        f = probe(*ep, *trust, d_.timing.connect_timeout_s / 2);
        if (f.text.empty()) f.text = "HQ did not accept the connection";
        return f;
    }

    auto stub = agent::AgentLink::NewStub(channel);
    Session s;
    s.stream = stub->Connect(&s.ctx);
    {
        std::lock_guard<std::mutex> lk(mu_);
        session_ = &s;
        s.number = ++sessions_;
        if (!running_ || !paired_) s.ctx.TryCancel();
    }
    const std::string epoch = d_.outbox.spool().epoch(); // a reset restarts the numbering
    std::thread reader([&] { read_loop(s); });
    std::thread writer([&] { write_loop(s); });
    std::string gave_up;
    {
        // This thread only watches: a dead network leaves both others blocked.
        const HqSpool& spool = d_.outbox.spool();
        std::unique_lock<std::mutex> lk(mu_);
        while (!s.ended)
        {
            cv_.wait_for(lk, std::chrono::seconds(1));
            const auto now = Clock::now();
            const auto silence = seconds(s.greeted ? std::max(d_.timing.silence_timeout_s, 3 * s.heartbeat_s) : d_.timing.connect_timeout_s);
            if (!s.ended && spool.epoch() != epoch)
            {
                gave_up = "the spool was started again";
                break;
            }
            if (s.ended || (now - s.heard < silence && (s.in_flight.empty() || now - s.progress < silence))) continue;
            gave_up = now - s.heard >= silence ? "HQ stopped answering" : "HQ stopped storing what the device sends";
            break;
        }
    }
    // Otherwise the stream is over already, and cancelling could hide HQ's reason.
    if (!gave_up.empty()) s.ctx.TryCancel();
    cv_.notify_all();
    reader.join();
    writer.join();
    const grpc::Status end = s.stream->Finish();
    {
        std::lock_guard<std::mutex> lk(mu_);
        session_ = nullptr;
        for (auto& kv : upload_urls_) kv.second.clear();
        f.was_online = s.greeted;
        // An HQ that accepts and then drops us must not be redialled in a tight loop.
        f.stable = s.greeted && Clock::now() - s.greeted_at >= seconds(d_.timing.stable_after_s);
    }
    cv_.notify_all();
    if (!gave_up.empty()) { f.text = gave_up; }
    else if (end.error_code() == grpc::StatusCode::UNAUTHENTICATED)
    {
        f.kind = Failure::Kind::Rejected;
        f.text = "HQ refused this device's credential: it was revoked, or the device was removed or disabled";
    }
    else { f.text = end.ok() ? "HQ closed the connection" : utf8_clean(end.error_message()); }
    return f;
}

/// @brief Receive until the stream ends.
/// @param s The session.
void HqLink::read_loop(Session& s)
{
    agent::ServerFrame f;
    while (s.stream->Read(&f)) on_frame(s, f);
    std::lock_guard<std::mutex> lk(mu_);
    s.ended = true;
    cv_.notify_all();
}

/// @brief Handle one frame from HQ.
/// @param s The session.
/// @param f The frame.
void HqLink::on_frame(Session& s, const agent::ServerFrame& f)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        s.heard = Clock::now();
        if (paired_) st_.last_online_unix_ms = d_.ts.wall_ns() / 1'000'000;
    }
    if (f.has_heartbeat_ack())
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto& a = f.heartbeat_ack();
        if (a.next_heartbeat_interval_s() > 0) s.heartbeat_s = std::clamp(double(a.next_heartbeat_interval_s()), 1.0, 600.0);
        s.next_heartbeat = std::min(s.next_heartbeat, Clock::now() + seconds(s.heartbeat_s));
        if (a.server_time_unix_ms() > 0)
        {
            hq_offset_ms_ = a.server_time_unix_ms() - int64_t(d_.ts.mono_ns() / 1'000'000);
            hq_time_known_ = true;
        }
        if (s.greeted) return;
        s.greeted = true;
        s.greeted_at = s.heard;
        if (paired_)
        {
            state_ = "online";
            last_error_.clear();
            d_.log.info("istate", "online at HQ " + st_.endpoint);
        }
        cv_.notify_all();
    }
    else if (f.has_frame_ack())
    {
        const auto& a = f.frame_ack();
        {
            std::lock_guard<std::mutex> lk(mu_);
            // Only what this connection sent can be acked by it.
            if (a.spool_epoch() != d_.outbox.spool().epoch() || s.in_flight.empty() || a.up_to_seq() < s.in_flight.front().first) return;
            while (!s.in_flight.empty() && s.in_flight.front().first <= a.up_to_seq())
            {
                s.in_flight_bytes -= s.in_flight.front().second;
                s.in_flight.pop_front();
            }
            s.progress = s.heard;
            if (!paired_) return;
        }
        d_.outbox.ack(a.spool_epoch(), a.up_to_seq());
        cv_.notify_all();
    }
    else if (f.has_command())
    {
        if (d_.on_command) d_.on_command(f.command());
    }
    else if (f.has_config_push())
    {
        if (d_.on_config_push) d_.on_config_push(f.config_push());
    }
    else if (f.has_signed_upload_url())
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = upload_urls_.find(f.signed_upload_url().request_ref());
        if (it != upload_urls_.end()) it->second = f.signed_upload_url().upload_url();
        cv_.notify_all();
    }
}

/// @brief Send heartbeats, live frames and the outbox until the stream ends.
/// @param s The session.
void HqLink::write_loop(Session& s)
{
    uint64_t sent = d_.outbox.spool().acked_seq();
    std::string id, credential;
    {
        std::lock_guard<std::mutex> lk(mu_);
        id = st_.device_id;
        credential = st_.credential;
    }
    const auto heartbeat = [&] {
        agent::AgentFrame f;
        auto* h = f.mutable_heartbeat();
        h->set_device_id(id);
        h->set_credential_token(credential);
        h->set_sent_at_unix_ms(d_.ts.wall_ns() / 1'000'000);
        h->set_agent_version(INSTR_VERSION);
        return f;
    };
    bool ok = s.stream->Write(heartbeat());
    {
        std::unique_lock<std::mutex> lk(mu_);
        s.next_heartbeat = Clock::now() + seconds(s.heartbeat_s);
        cv_.wait(lk, [&] { return s.greeted || s.ended; });
        ok = ok && s.greeted;
    }
    if (ok && d_.identity)
    {
        agent::AgentFrame f;
        *f.mutable_identity() = d_.identity();
        f.mutable_identity()->set_config_revision(config_revision());
        ok = s.stream->Write(f);
    }
    while (ok)
    {
        std::deque<agent::AgentFrame> batch;
        size_t room = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (s.ended || !running_ || !paired_) break;
            batch.swap(s.live);
            if (Clock::now() >= s.next_heartbeat)
            {
                batch.push_back(heartbeat());
                s.next_heartbeat = Clock::now() + seconds(s.heartbeat_s);
            }
            if (s.in_flight_bytes < kWindowBytes) room = kWindowFrames - std::min(kWindowFrames, s.in_flight.size());
        }
        if (auto health = d_.outbox.take_health())
        {
            agent::AgentFrame f;
            *f.mutable_health() = std::move(*health);
            batch.push_back(std::move(f));
        }
        for (const auto& f : batch) ok = ok && s.stream->Write(f);
        size_t durable = 0;
        if (ok && room)
        {
            auto frames = d_.outbox.read(sent, std::min<size_t>(room, 64), kWindowBytes / 4);
            durable = frames.size();
            for (const auto& o : frames)
            {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (s.ended || !paired_) return;
                    if (s.in_flight.empty()) s.progress = Clock::now();
                    s.in_flight.push_back({o.seq, o.frame.ByteSizeLong()});
                    s.in_flight_bytes += s.in_flight.back().second;
                }
                ok = ok && s.stream->Write(o.frame);
                sent = o.seq;
            }
        }
        if (!ok || durable || !batch.empty()) continue;
        std::unique_lock<std::mutex> lk(mu_);
        if (s.ended || !running_ || !s.live.empty()) continue;
        // Bounded, because a frame stored just before this wait does not wake it.
        cv_.wait_until(lk, std::min(s.next_heartbeat, Clock::now() + std::chrono::seconds(1)));
    }
    std::lock_guard<std::mutex> lk(mu_);
    s.ended = true;
    cv_.notify_all();
}

/// @brief Send a frame that is not kept.
/// @param frame The frame.
/// @return False when not online.
bool HqLink::send_live(const agent::AgentFrame& frame)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!session_ || !session_->greeted || session_->ended) return false;
    session_->live.push_back(frame);
    cv_.notify_all();
    return true;
}

/// @brief Ask HQ for an upload URL.
/// @param req Request; request_ref is filled in.
/// @param timeout_s Longest wait, also for the link to come up.
/// @param stopping Polled while waiting; true gives up.
/// @return The URL, or Unavailable.
Result<std::string> HqLink::request_upload_url(agent::LogUploadRequest req, double timeout_s, const std::function<bool()>& stopping)
{
    const auto until = Clock::now() + seconds(timeout_s);
    std::unique_lock<std::mutex> lk(mu_);
    const uint64_t gen = generation_;
    const std::string ref = random_tag() + "-" + std::to_string(next_ref_++);
    req.set_request_ref(ref);
    agent::AgentFrame frame;
    *frame.mutable_log_upload_request() = req;
    upload_urls_[ref] = "";
    uint64_t asked = 0;
    std::string url;
    while (url.empty() && paired_ && generation_ == gen && Clock::now() < until && !(stopping && stopping()))
    {
        // Asked again on every new connection: the question is not durable.
        if (session_ && session_->number != asked && session_->greeted && !session_->ended)
        {
            asked = session_->number;
            session_->live.push_back(frame);
            cv_.notify_all();
        }
        cv_.wait_for(lk, std::chrono::milliseconds(200));
        url = upload_urls_[ref];
    }
    upload_urls_.erase(ref);
    if (url.empty()) return Result<std::string>::fail(Errc::Unavailable, "HQ gave no upload address", "upload");
    return Result<std::string>::good(url);
}

} // namespace istate
} // namespace instr
