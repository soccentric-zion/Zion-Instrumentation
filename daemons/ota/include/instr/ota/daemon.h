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
 * @file daemons/ota/include/instr/ota/daemon.h
 * @brief ota daemon facade: agent client, command table and spoke (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "instr/common/command_table.h"
#include "instr/common/config_sink.h"
#include "instr/common/filesystem.h"
#include "instr/common/log.h"
#include "instr/common/timestamps.h"
#include "instr/ota/agent_client.h"
#include "instr/ota/domain.h"
#include "instr/transport/transport.h"
#include "ota.grpc.pb.h"

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{
using namespace domain;
using namespace instr::transport;

/// @brief Progress or state change reported to istate.
struct OtaProgressEvent
{
    std::string stage;          ///< Install phase, or trial / confirmed / rolled_back.
    double progress = 0;        ///< 0..1.
    std::string message;        ///< Human-readable detail.
    std::string from_version;   ///< Version updated from.
    std::string to_version;     ///< Version updating to.
};

/// @brief Reads a package chunk by chunk.
class PackageReader
{
  public:
    virtual ~PackageReader() = default;
    /// @brief Next chunk, at most 256 KiB; empty at the end.
    /// @return The chunk, or why the source broke.
    virtual Result<std::string> next() = 0;
};

/// @brief Arguments of the "upload" command.
struct UploadJob
{
    std::string transfer_id;   ///< Names the package istate offers.
    std::string filename;      ///< Informational.
    uint64_t size_bytes = 0;   ///< Whole package.
    std::string sha256;        ///< Lowercase hex; empty = unknown, and then no resume.
};

/// @brief What the daemon does: passes updates to the agent and keeps track of them.
///
/// It never touches a slot, the bootloader environment or a package file.
class OtaCore
{
  public:
    /// @brief Opens the package at an offset.
    using FetchFn = std::function<Result<std::unique_ptr<PackageReader>>(uint64_t offset)>;

    /// @brief Bind the core.
    /// @param fs Storage backend.
    /// @param agent Client of the OTA agent.
    /// @param ts Clock.
    /// @param log Logger.
    /// @param state_dir Private directory, /pst/state/ota on a device.
    OtaCore(IFileSystem& fs, AgentClient& agent, TimeSource& ts, Logger& log, std::string state_dir);
    ~OtaCore();
    OtaCore(const OtaCore&) = delete;
    OtaCore& operator=(const OtaCore&) = delete;

    /// @brief Apply an istate-delivered config document (§7.9, §9; validates values).
    /// @param doc Parsed, schema-validated document.
    /// @return ok(), or an error describing why the values were refused.
    Error apply_config(const ConfigDocument& doc);
    /// @brief Current policy.
    OtaConfig config() const;
    /// @brief Why an unattended install may not start now.
    /// @return The reason, or empty when it may.
    std::string hold_reason() const;

    /// @brief Slots, phase and staged package, straight from the agent.
    /// @return JSON: available, error, slots, phase, percent, package_id, package_version, detail.
    JValue status();
    /// @brief Send a package to the agent and inspect it.
    ///
    /// Resumes what the agent already holds of the same package. A package that is
    /// unsigned, or built for other hardware, is deleted again.
    /// @param job What to send.
    /// @param fetch Package source.
    /// @return JSON: ok, error, package_id, version, signature_valid, compatible, warnings.
    Result<JValue> upload(const UploadJob& job, const FetchFn& fetch);
    /// @brief Inspect a staged package.
    /// @param package_id Staged package.
    Result<JValue> inspect(const std::string& package_id);
    /// @brief Install a staged package into the inactive slot.
    /// @param package_id Staged package.
    /// @param unattended True when nobody is watching: maintenance windows apply.
    Result<JValue> install(const std::string& package_id, bool unattended);
    /// @brief Cancel the upload or install in progress.
    Error cancel();
    /// @brief Delete a staged package.
    /// @param package_id Package to delete.
    Error discard(const std::string& package_id);
    /// @brief The agent.
    AgentClient& agent()
    {
        return agent_;
    }
    /// @brief Clock.
    TimeSource& clock()
    {
        return ts_;
    }

    /// @brief Periodic look at the slots: reports trial, confirmed and rolled back once each.
    void poll();
    /// @brief Route progress events.
    /// @param f Receives each event.
    void set_event_sink(std::function<void(const OtaProgressEvent&)> f);
    /// @brief Abort what is running and join the watcher.
    void stop();

  private:
    /// @brief What must survive a restart.
    struct Saved
    {
        std::string package_id;        ///< Staged package.
        std::string package_version;   ///< Its version.
        std::string slot;              ///< Slot last seen running.
        std::string health;            ///< Its health then.
        std::string version;           ///< Its version then.
    };
    /// @brief Send an event to the sink.
    void emit(const OtaProgressEvent& ev);
    /// @brief Write saved_. Call without mu_.
    void save();
    /// @brief Forget a package (takes mu_); the caller sees to save().
    /// @return True when it was the staged one.
    bool forget_package(const std::string& package_id);
    /// @brief Follow the agent's install unless that is already happening.
    void ensure_watching();
    /// @brief Body of the watcher thread.
    void watch_loop();
    /// @brief The transfer itself, with resume.
    /// @return Package id.
    Result<std::string> transfer(const UploadJob& job, const FetchFn& fetch);

    IFileSystem& fs_;           ///< Storage backend.
    AgentClient& agent_;        ///< OTA agent.
    TimeSource& ts_;            ///< Clock.
    Logger& log_;               ///< Logger.
    std::string state_path_;    ///< File behind saved_.

    std::mutex file_mu_;        ///< One write of the file at a time; taken before mu_.
    mutable std::mutex mu_;     ///< Guards everything below up to watch_mu_. Never held during a file operation.
    OtaConfig cfg_;             ///< Policy.
    bool configured_ = false;   ///< istate delivered cfg_; until then the windows are not known.
    Saved saved_;               ///< Persistent state.
    std::atomic<bool> unsaved_{false};   ///< saved_ changed and nobody has written it yet.
    std::string phase_;         ///< Last phase the watcher saw.
    uint32_t percent_ = 0;      ///< Last percentage the watcher saw.
    std::string failure_;       ///< Why the last install failed.
    std::function<void(const OtaProgressEvent&)> sink_;   ///< Event sink.

    std::mutex watch_mu_;       ///< Guards watcher_.
    std::thread watcher_;       ///< Follows the agent's install events.
    std::atomic<bool> watching_{false};     ///< The watcher is running.
    std::atomic<bool> stopping_{false};     ///< stop() was called.
    std::atomic<bool> uploading_{false};    ///< One upload at a time.
    std::atomic<bool> cancel_upload_{false};   ///< cancel() was called for it.
    std::atomic<uint64_t> upload_done_{0};  ///< Bytes the agent holds.
    std::atomic<uint64_t> upload_total_{0}; ///< Bytes expected.
};

/// @brief Build the ota ctrl command table.
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_ota_table(OtaCore* core);

/// @brief Runs tasks one after another on its own thread.
class TaskQueue
{
  public:
    /// @brief Start the thread.
    TaskQueue();
    ~TaskQueue();
    /// @brief Add a task.
    /// @param f Work to run.
    void post(std::function<void()> f);
    /// @brief Finish the running task, drop the rest, join.
    void stop();

  private:
    std::mutex mu_;                             ///< Guards tasks_ and stopped_.
    std::condition_variable cv_;                ///< Wakes the thread.
    std::deque<std::function<void()>> tasks_;   ///< Waiting tasks.
    bool stopped_ = false;                      ///< Set by stop().
    std::thread thread_;                        ///< Worker.
};

/// @brief Spoke: transport to istate plus the schema-validated config sink.
class OtaSpoke
{
  public:
    /// @brief Wire the channel, config sink and handlers together.
    /// @param core Domain core.
    /// @param log Logger.
    /// @param table Command table.
    /// @param hub_target istate gRPC target.
    /// @param build_version Build version to advertise.
    OtaSpoke(OtaCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version);
    ~OtaSpoke();
    /// @brief Start the channel.
    void start();
    /// @brief Stop the channel and abort what is running.
    void stop();
    /// @brief True while registered with istate.
    bool registered() const
    {
        return channel_->registered();
    }
    /// @brief Install the schema every config delivery must satisfy (R4, §9).
    /// @param schema Schema every config delivery must satisfy.
    void set_schema(JValue schema);
    /// @brief Revision of the last config applied.
    uint64_t config_revision() const
    {
        return channel_->config_revision();
    }
    /// @brief Queue a progress event to istate.
    /// @param ev Progress event to queue.
    void send_event(const OtaProgressEvent& ev);

  private:
    /// @brief Run one command and ack it.
    void run(const common::Command& cmd);
    /// @brief The "upload" command: the only one that needs istate's package stream.
    void ask_status(const common::Command& cmd);
    CommandResult run_upload(const std::string& json_args);

    OtaCore* core_;                        ///< Domain core (not owned).
    Logger* log_;                          ///< Logger (not owned).
    const CommandTable* table_;            ///< Command table (not owned).
    std::unique_ptr<ConfigSink> config_sink_;    ///< Validates and applies config deliveries.
    std::unique_ptr<OtaHub::Stub> hub_;    ///< For FetchPackage, beside the channel.
    std::mutex fetch_mu_;                  ///< Guards fetch_ctx_.
    grpc::ClientContext* fetch_ctx_ = nullptr;   ///< Package stream in flight.
    bool stopped_ = false;                 ///< No new package stream (guarded by fetch_mu_).
    std::unique_ptr<SpokeChannel<ota::OtaHub, ota::OtaSpokeFrame, ota::OtaHubFrame>> channel_;   ///< gRPC channel to istate.
    // An upload takes minutes and an inspection seconds. They have their own
    // threads so that status and cancel still answer, and so that the channel
    // keeps answering liveness pings.
    std::unique_ptr<TaskQueue> uploads_;   ///< Runs "upload".
    std::unique_ptr<TaskQueue> packages_;  ///< Runs "install" and "inspect".
    std::unique_ptr<TaskQueue> commands_;  ///< Runs everything else.
    std::unique_ptr<TaskQueue> questions_; ///< Runs "status" and "window-check": they do not wait for the others.
    std::mutex asked_mu_;                  ///< Guards asked_.
    std::vector<uint64_t> asked_;          ///< "status" commands that wait for the next answer.
};

} // namespace ota
} // namespace instr
