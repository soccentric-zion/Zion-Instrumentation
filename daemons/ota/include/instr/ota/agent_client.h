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
 * @file daemons/ota/include/instr/ota/agent_client.h
 * @brief gRPC client of Zion-OTA-Agent, the only process that runs swupdate (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "instr/common/error.h"
#include "zion/ota/v1/ota.grpc.pb.h"

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{
namespace agent_pb = ::zion::ota::v1;

/// @brief One A/B slot as the agent reports it.
struct SlotView
{
    std::string name;         ///< "A" / "B".
    std::string os_version;   ///< Empty when the agent cannot read it.
    std::string health;       ///< unknown / confirmed / trial / pending-boot / failed.
    bool running = false;     ///< The booted slot.
    bool next_boot = false;   ///< The slot the bootloader selects next.
};

/// @brief Layout of the device, or why it is not known.
struct AgentStatus
{
    bool available = false;        ///< false = the agent did not answer; the rest is empty.
    std::string error;             ///< Why, when not available.
    std::vector<SlotView> slots;   ///< Real slots only.
    std::string phase;             ///< See phase_name().
    std::string blocked_reason;    ///< Why nothing can be installed now, if so.
    /// @brief The booted slot.
    /// @return The slot, or nullptr when the agent could not tell.
    const SlotView* running() const;
};

/// @brief What the agent found inside a staged package.
struct Inspection
{
    bool signature_valid = false;        ///< Signed by the key in this image.
    std::string signature_detail;        ///< Reason when not.
    bool compatible = false;             ///< Built for this hardware revision.
    std::string compat_detail;           ///< Reason when not.
    std::string version;                 ///< Package version.
    std::vector<std::string> warnings;   ///< Downgrade, same version...
};

/// @brief How much of an upload the agent holds.
struct UploadState
{
    bool exists = false;     ///< Anything held under this id.
    bool complete = false;   ///< Fully staged and checked.
    uint64_t received = 0;   ///< Bytes held.
};

/// @brief One upload attempt.
struct UploadSpec
{
    std::string upload_id;   ///< 32 lowercase hex characters.
    std::string filename;    ///< Informational.
    uint64_t size_bytes = 0; ///< Whole package.
    std::string sha256;      ///< Lowercase hex; empty = the agent cannot check it.
    uint64_t offset = 0;     ///< Where this attempt starts.
};

/// @brief Blocking calls to the agent. Every method may be used from any thread.
class AgentClient
{
  public:
    /// @brief Yields the next chunk; an empty string ends the stream.
    using NextChunk = std::function<Result<std::string>()>;
    /// @brief Receives install events; return false to stop watching.
    using OnEvent = std::function<bool(const agent_pb::InstallEvent&)>;

    /// @brief Bind to the agent's socket; nothing is dialled yet.
    /// @param target gRPC target, "unix:/run/zion-ota/agent.sock" on a device.
    explicit AgentClient(const std::string& target);

    /// @brief Layout and phase.
    /// @return The status; available=false with a reason when the agent does not answer.
    AgentStatus status();
    /// @brief Bytes held for an upload id.
    /// @param upload_id Upload to look up.
    /// @return The state, or why the agent could not say.
    Result<UploadState> upload_state(const std::string& upload_id);
    /// @brief One upload attempt from @p spec.offset to the end.
    /// @param spec What is being sent.
    /// @param next Chunk source, already positioned at the offset.
    /// @return The package id, or an error. Errc::Unavailable means the attempt may be resumed.
    Result<std::string> upload(const UploadSpec& spec, const NextChunk& next);
    /// @brief Signature, compatibility and version of a staged package.
    /// @param package_id Staged package.
    /// @return The findings, or an error.
    Result<Inspection> inspect(const std::string& package_id);
    /// @brief Start installing into the inactive slot.
    /// @param package_id Staged package.
    /// @param expected_running_version Refuse if the device runs something else; empty = do not check.
    /// @return The install id, or the agent's refusal.
    Result<std::string> start_install(const std::string& package_id, const std::string& expected_running_version);
    /// @brief Follow the active or last install until it ends.
    /// @param install_id Install to follow; empty = the current one.
    /// @param from_sequence Continue after this event.
    /// @param on_event Receives each event.
    /// @return ok() when the stream ended by itself, or why it broke.
    Error watch(const std::string& install_id, uint64_t from_sequence, const OnEvent& on_event);
    /// @brief Cancel the running install, where still possible.
    Error cancel();
    /// @brief Reboot into the freshly installed slot.
    Error reboot();
    /// @brief Confirm the running slot. Never forced: a failing health check refuses it.
    Error confirm();
    /// @brief Go back to the previous slot.
    /// @return True when the device is rebooting for it.
    Result<bool> rollback();
    /// @brief Delete a staged package.
    /// @param package_id Package to delete.
    Error discard(const std::string& package_id);

    /// @brief Abort every call in flight and refuse new ones (daemon stop).
    void shutdown();
    /// @brief Abort the uploads in flight; the agent keeps what it received.
    void abort_uploads();

  private:
    /// @brief Registers a context for the length of one call so shutdown() can cancel it.
    class Call;

    std::shared_ptr<grpc::Channel> channel_;      ///< Channel to the agent.
    std::unique_ptr<agent_pb::Ota::Stub> stub_;   ///< Stub on that channel.
    std::unique_ptr<agent_pb::Ota::Stub> upload_stub_; ///< On a connection of its own.
    std::mutex mu_;                               ///< Guards calls_ and uploads_.
    std::set<grpc::ClientContext*> calls_;        ///< Calls in flight.
    std::set<grpc::ClientContext*> uploads_;      ///< The uploads among them.
    std::atomic<bool> stopped_{false};            ///< Set by shutdown().
};

/// @brief Install phase as istate's UpdateStatus carries it.
/// @param p Agent phase.
/// @return idle / verifying / preparing / writing-rootfs / writing-boot / finalizing /
/// awaiting-reboot / failed / cancelled.
const char* phase_name(agent_pb::InstallPhase p);

/// @brief True while the agent is installing.
/// @param phase Name from phase_name().
/// @return True for verifying to finalizing.
bool phase_active(const std::string& phase);

} // namespace ota
} // namespace instr
