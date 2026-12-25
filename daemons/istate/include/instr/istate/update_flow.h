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
 * @file daemons/istate/include/instr/istate/update_flow.h
 * @brief an update ordered by HQ, from download to confirmation, across the reboot (REQ §7.9, §11)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "instr/common/filesystem.h"
#include "instr/common/json.h"
#include "instr/common/log.h"
#include "instr/common/timestamps.h"
#include "instr/istate/package_source.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Where an update ordered by HQ stands. The values equal zionhq UpdateProgress.Phase.
enum class UpdatePhase
{
    None = 0,          ///< No update yet.
    Downloading = 1,   ///< The package is on its way to the OTA agent, or waits for a window.
    Installing = 2,    ///< The agent writes the inactive slot.
    Rebooting = 3,     ///< Installed; the device restarts into it.
    Trial = 4,         ///< Running the new slot, not confirmed yet.
    Confirmed = 5,     ///< Done.
    Failed = 6,        ///< Not installed; the old system keeps running.
    RolledBack = 7,    ///< The new slot did not hold; the old one is running again.
};

/// @brief What HQ asks for.
struct UpdateRequest
{
    std::string command_id;    ///< HQ command this answers; echoed in reports.
    std::string rollout_id;    ///< Echoed in reports.
    std::string artifact_id;   ///< Echoed in reports.
    std::string version;       ///< Must equal the package's version; empty = do not check.
    std::string sha256;        ///< Lowercase hex, required.
    uint64_t size_bytes = 0;   ///< Required.
    std::string path;          ///< Downloaded package. The flow deletes it once it is no longer needed.
};

/// @brief One progress report.
struct UpdateReport
{
    std::string command_id;        ///< From the request.
    std::string rollout_id;        ///< From the request.
    std::string artifact_id;       ///< From the request.
    UpdatePhase phase = UpdatePhase::None;   ///< Where it stands.
    uint32_t percent = 0;          ///< Within the phase.
    std::string detail;            ///< Why it failed, or what it waits for.
    std::string running_version;   ///< OS version running now; empty when not known.
};

/// @brief What the flow needs from the ota spoke.
class UpdateBackend
{
  public:
    virtual ~UpdateBackend() = default;
    /// @brief The spoke's "status" document.
    virtual Result<JValue> status() = 0;
    /// @brief Send a package to the agent; blocks until it is staged and inspected.
    /// @param filename Informational.
    /// @param size_bytes Package size.
    /// @param sha256 Expected digest; may be empty.
    /// @param source The package.
    /// @param keep_going Polled while waiting; false aborts.
    /// @return The spoke's "upload" document.
    virtual Result<JValue> upload(const std::string& filename, uint64_t size_bytes, const std::string& sha256, std::shared_ptr<PackageSource> source, const std::function<bool()>& keep_going) = 0;
    /// @brief Run another spoke command.
    /// @param op Command name.
    /// @param args Its arguments.
    virtual Result<JValue> command(const std::string& op, const JValue& args) = 0;
};

/// @brief Runs one update at a time and remembers it across restarts and reboots.
class UpdateFlow
{
  public:
    /// @brief Receives reports. Returns true once the report is stored for delivery.
    using Sink = std::function<bool(const UpdateReport&)>;
    /// @brief How often things are looked at.
    struct Timing
    {
        int poll_ms = 1000;              ///< Between two looks at a running install.
        int trial_poll_ms = 5000;        ///< Between two looks at a slot on trial.
        int window_poll_ms = 60000;      ///< Between two looks at the maintenance window.
        int reboot_retry_ms = 120000;    ///< A reboot that did not happen is asked for again.
        int agent_patience_ms = 600000;  ///< How long the agent may stay silent during an install.
    };

    /// @brief Bind the flow.
    /// @param fs Storage backend.
    /// @param ts Clock; its boot id tells a reboot from a restart of istate.
    /// @param log Logger.
    /// @param backend The ota spoke.
    /// @param path File that remembers the update.
    /// @param reboot Reboots the device when the agent cannot.
    UpdateFlow(IFileSystem& fs, TimeSource& ts, Logger& log, UpdateBackend& backend, std::string path, std::function<Error()> reboot);
    /// @brief Same, with other timing (tests).
    UpdateFlow(IFileSystem& fs, TimeSource& ts, Logger& log, UpdateBackend& backend, std::string path, std::function<Error()> reboot, Timing timing);
    ~UpdateFlow();
    UpdateFlow(const UpdateFlow&) = delete;
    UpdateFlow& operator=(const UpdateFlow&) = delete;

    /// @brief Would an update be accepted now? Ask before opening the download.
    /// @param req The update.
    /// @return ok(), Busy during another install or an unconfirmed trial, Unavailable without the agent.
    Error can_start(const UpdateRequest& req);
    /// @brief Start an update; returns as soon as it is accepted.
    /// @param req The update.
    /// @param source The package, when it is not in the file req.path. Such an
    ///        update cannot go on by itself if istate restarts during the transfer.
    /// @return ok(), or why it was refused. A refusal changes and reports nothing.
    Error start(const UpdateRequest& req, std::shared_ptr<PackageSource> source = nullptr);
    /// @brief Continue what an earlier run of istate left. Call once at startup.
    void resume();
    /// @brief Announce stop() without waiting: from here on nothing counts as a failure.
    void begin_stop()
    {
        stop_ = true;
    }
    /// @brief Stop working; the update stays on record.
    void stop();
    /// @brief True from start() until the update is confirmed, failed or rolled back.
    bool active() const;
    /// @brief Install the report sink. An end result it has not stored yet is sent again.
    /// @param sink Receives the reports.
    void set_sink(Sink sink);
    /// @brief The current or last update.
    UpdateReport last() const;

  private:
    /// @brief What the file holds.
    struct Record
    {
        UpdateRequest req;                       ///< What was asked.
        UpdatePhase phase = UpdatePhase::None;   ///< Where it stands.
        std::string package_id;                  ///< Set once staged and accepted.
        std::string from_slot;                   ///< Slot running at the start.
        std::string from_version;                ///< Version running at the start.
        std::string target_slot;                 ///< Slot that was installed.
        std::string boot_id;                     ///< Boot during which it was installed.
        std::string detail;                      ///< Last detail.
        bool reported = false;                   ///< The end result is stored for delivery.
    };
    /// @brief The parts of the spoke's status the flow uses.
    struct View
    {
        bool available = false;     ///< The agent answered.
        std::string error;          ///< Why not.
        std::string phase;          ///< Install phase.
        std::string detail;         ///< Failure text.
        uint32_t percent = 0;       ///< Install progress.
        std::string slot;           ///< Running slot.
        std::string version;        ///< Running version.
        std::string health;         ///< Health of the running slot.
        std::string next;           ///< Slot booted next.
    };

    View look();
    Error admit(const UpdateRequest& req, View* seen);
    void launch(std::shared_ptr<PackageSource> source);
    void run(std::shared_ptr<PackageSource> source);
    bool download(std::shared_ptr<PackageSource> source);
    bool install();
    void wait_installed();
    void wait_rebooted();
    void observe_trial();
    /// @brief Move to a phase: persist first, then report.
    void enter(UpdatePhase phase, const std::string& detail);
    void fail(const std::string& why);
    /// @brief Delete the downloaded package.
    void drop_file();
    void report(uint32_t percent, const std::string& detail);
    void load();
    void save();
    Record record() const;
    /// @brief Sleep unless stopped.
    /// @return False when stopped.
    bool nap(int ms);

    IFileSystem& fs_;                 ///< Storage backend.
    TimeSource& ts_;                  ///< Clock.
    Logger& log_;                     ///< Logger.
    UpdateBackend& backend_;          ///< The ota spoke.
    std::string path_;                ///< Record file.
    std::function<Error()> reboot_;   ///< Fallback reboot.
    Timing timing_;                   ///< Intervals.

    std::mutex file_mu_;              ///< One write of the record at a time; taken before mu_.
    mutable std::mutex mu_;           ///< Guards the members below. Never held during a file operation.
    Record rec_;                      ///< Current or last update.
    Sink sink_;                       ///< Report sink.
    UpdateReport last_;               ///< Last report built.
    std::string running_version_;     ///< Last version seen running.

    std::mutex start_mu_;             ///< One start() at a time.
    std::atomic<bool> stop_{false};   ///< stop() was called.
    std::thread worker_;              ///< Runs the update.
};

} // namespace istate
} // namespace instr
