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
 * @file daemons/istate/include/instr/istate/hq_link.h
 * @brief The device's side of AgentLink: pairing, the TLS stream to HQ, and delivery of the outbox.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "zionhq/agent.grpc.pb.h"

#include "instr/common/filesystem.h"
#include "instr/common/log.h"
#include "instr/common/timestamps.h"
#include "instr/istate/hq_outbox.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Where HQ is. The default port is 50051.
struct HqEndpoint
{
    std::string host;   ///< Name or address, without brackets.
    int port = 50051;   ///< TCP port.

    /// @brief Parse "host", "host:port" or "[v6]:port".
    /// @param text User input.
    /// @return The endpoint, or InvalidArgument.
    static Result<HqEndpoint> parse(const std::string& text);
    /// @brief host:port, with brackets around an IPv6 address.
    /// @return The text form.
    std::string str() const;
};

/// @brief Delays and limits of the link; changed only by tests.
struct HqLinkTiming
{
    double pair_timeout_s = 20;      ///< Whole pairing exchange.
    double connect_timeout_s = 20;   ///< TCP and TLS set-up, and again for the first answer.
    double backoff_base_s = 2;       ///< First reconnect delay.
    double backoff_max_s = 60;       ///< Reconnect delay cap.
    double stable_after_s = 10;      ///< A session shorter than this does not start the backoff over.
    double rejected_retry_s = 300;   ///< Reconnect delay after HQ refused the credential.
    double silence_timeout_s = 90;   ///< Reconnect when HQ says nothing, or does not ack a frame, for this long.
};

/// @brief Keeps one AgentLink stream to HQ open while the device is paired.
///
/// The stream is always TLS with a verified certificate. There is no option,
/// build flag or environment variable that turns this off.
class HqLink
{
  public:
    /// @brief What the link needs from istate.
    struct Deps
    {
        IFileSystem& fs;                 ///< Storage backend.
        TimeSource& ts;                  ///< Clock.
        Logger& log;                     ///< Logger.
        HqOutbox& outbox;                ///< Frames to deliver; must outlive the link.
        std::string state_path;          ///< hq-link.yaml.
        std::function<zionhq::agent::DeviceIdentity()> identity;   ///< Asked on every connect; the link fills in config_revision.
        std::function<void(const zionhq::agent::Command&)> on_command;         ///< Must return quickly.
        std::function<void(const zionhq::agent::ConfigPush&)> on_config_push;  ///< Runs on the link's reader thread.
        std::string system_ca_file = "/etc/ssl/certs/ca-certificates.crt";     ///< Trusted when pairing gave no CA.
        int64_t build_epoch_s = 0;       ///< A clock before this is wrong; 0 = the build date.
        HqLinkTiming timing;             ///< Delays.
    };
    /// @brief Bind the link and load the stored pairing.
    /// @param deps See Deps.
    explicit HqLink(Deps deps);
    ~HqLink();
    HqLink(const HqLink&) = delete;
    HqLink& operator=(const HqLink&) = delete;

    /// @brief Start connecting whenever paired.
    void start();
    /// @brief Close the stream and stop.
    void stop();

    /// @brief Outcome of pair().
    struct PairResult
    {
        bool ok = false;          ///< Paired.
        std::string code;         ///< Error code of PairHqReply.
        std::string error;        ///< Text for the operator.
        std::string device_id;    ///< Id HQ gave the device.
    };
    /// @brief Exchange a pairing token for a credential; blocks for up to pair_timeout_s.
    /// @param endpoint HQ address.
    /// @param token Single-use token.
    /// @param ca_pem Private CA; empty = system trust store.
    /// @return The outcome.
    PairResult pair(const std::string& endpoint, const std::string& token, const std::string& ca_pem);
    /// @brief Disconnect and delete the credential and everything queued for that HQ.
    /// @return ok(), NotFound when not paired, or the storage error.
    Error unpair();

    /// @brief What GetHqLink reports.
    struct Status
    {
        std::string state = "unpaired";   ///< unpaired / connecting / online / offline / rejected.
        std::string endpoint;             ///< HQ address.
        std::string device_id;            ///< This device at HQ.
        std::string last_error;           ///< Why it is not online; starts with "clock:" when the clock is wrong.
        int64_t last_online_unix_ms = 0;  ///< Last time HQ was heard.
        uint64_t config_revision = 0;     ///< Last HQ configuration applied.
    };
    /// @brief Current state.
    /// @return The status.
    Status status() const;

    /// @brief Device id at HQ; empty when not paired.
    std::string device_id() const;
    /// @brief CA given at pairing; empty = system trust store.
    std::string ca_pem() const;
    /// @brief Ed25519 public key that signs configurations, 32 raw bytes; empty when HQ has none.
    std::string signing_key() const;
    /// @brief Last HQ configuration revision applied.
    uint64_t config_revision() const;
    /// @brief Remember an applied configuration revision.
    /// @param revision The revision.
    /// @return ok(), or the storage error.
    Error set_config_revision(uint64_t revision);
    /// @brief Best known time: HQ's clock once it was heard in this run, else the device's.
    /// @return Unix time in milliseconds.
    int64_t now_unix_ms() const;

    /// @brief Send a frame that is not kept: it is lost with the connection.
    /// @param frame The frame.
    /// @return False when not online.
    bool send_live(const zionhq::agent::AgentFrame& frame);
    /// @brief Ask HQ for an upload URL.
    /// @param req Request; request_ref is filled in.
    /// @param timeout_s Longest wait, also for the link to come up.
    /// @param stopping Polled while waiting; true gives up.
    /// @return The URL, or Unavailable.
    Result<std::string> request_upload_url(zionhq::agent::LogUploadRequest req, double timeout_s, const std::function<bool()>& stopping);

  private:
    /// @brief Contents of hq-link.yaml.
    struct Stored
    {
        std::string endpoint;           ///< HQ address, normalised.
        std::string ca_pem;             ///< Private CA, or empty.
        std::string device_id;          ///< Device id.
        std::string credential;         ///< Long-lived credential.
        std::string signing_key;        ///< Raw Ed25519 public key.
        uint64_t config_revision = 0;   ///< Last applied.
        int64_t last_online_unix_ms = 0; ///< Saved when the link goes down.
    };
    /// @brief Why a connection attempt or a session ended.
    struct Failure
    {
        enum class Kind
        {
            Unreachable, ///< Network or HQ not there.
            Tls,         ///< Certificate refused.
            Clock,       ///< The device's clock is wrong.
            Rejected,    ///< HQ refused the credential.
        };
        Kind kind = Kind::Unreachable; ///< Cause.
        std::string text;              ///< Details.
        bool was_online = false;       ///< The session had been established.
        bool stable = false;           ///< …and lasted.
    };
    struct Session;

    void load();
    Error write_file(const Stored& st);
    Error save();
    bool clock_wrong(std::string* why) const;
    Result<std::string> roots(const std::string& ca_pem) const;
    std::shared_ptr<grpc::Channel> open_channel(const std::string& endpoint, const std::string& roots) const;
    Failure probe(const HqEndpoint& ep, const std::string& roots, double timeout_s) const;
    void run();
    Failure run_session(const Stored& st);
    void read_loop(Session& s);
    void write_loop(Session& s);
    void on_frame(Session& s, const zionhq::agent::ServerFrame& f);
    bool wait_retry(double seconds);

    Deps d_;                              ///< Collaborators.
    std::mutex pair_mu_;                  ///< One pair() or unpair() at a time.
    std::mutex file_mu_;                  ///< One change of the file at a time; taken after pair_mu_ and before mu_.
    mutable std::mutex mu_;               ///< Guards everything below. Never held during a file operation.
    std::condition_variable cv_;          ///< Any change below.
    Stored st_;                           ///< Stored pairing.
    bool paired_ = false;                 ///< st_ is valid.
    bool running_ = false;                ///< Thread should run.
    uint64_t generation_ = 0;             ///< Changes with every pair() and unpair().
    std::string state_ = "offline";       ///< State while paired.
    std::string last_error_;              ///< Reason while not online.
    bool hq_time_known_ = false;          ///< hq_offset_ms_ is valid.
    int64_t hq_offset_ms_ = 0;            ///< HQ time minus monotonic time.
    Session* session_ = nullptr;          ///< Open session.
    uint64_t sessions_ = 0;               ///< Sessions opened so far.
    uint64_t next_ref_ = 1;               ///< Upload request numbering.
    std::map<std::string, std::string> upload_urls_; ///< request_ref to URL, empty until answered.
    std::thread thread_;                  ///< Runs run().
};

} // namespace istate
} // namespace instr
