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
 * @file daemons/istate/include/instr/istate/hq_outbox.h
 * @brief Turns what the daemons report into AgentLink frames and keeps them in the HQ spool.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "zionhq/agent.pb.h"

#include "instr/common/filesystem.h"
#include "instr/common/log.h"
#include "instr/common/timestamps.h"
#include "instr/istate/hq_spool.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Copy of @p s in which every byte that is not valid UTF-8 is replaced.
///
/// Kernel log lines may hold anything, and a protobuf string that is not UTF-8
/// makes HQ refuse the whole stream.
/// @param s Any bytes.
/// @return Valid UTF-8.
std::string utf8_clean(const std::string& s);

/// @brief Everything on its way to HQ.
///
/// Faults, alarms, events and reports are always kept. Telemetry is kept only
/// while the device is paired: before that nobody will ever ask for it.
class HqOutbox
{
  public:
    /// @brief Bind the outbox.
    /// @param fs Storage backend.
    /// @param ts Clock.
    /// @param log Logger.
    /// @param cfg Where the spool is and how large it may get.
    HqOutbox(IFileSystem& fs, TimeSource& ts, Logger& log, HqSpoolConfig cfg);

    /// @brief Open the spool. Until then nothing is stored.
    /// @return ok(), or the storage error.
    Error open();
    /// @brief Keep telemetry (paired) or not.
    /// @param paired Whether the device is paired.
    void set_paired(bool paired);
    /// @brief Called after each stored frame.
    /// @param f Callback; must not block.
    void set_wake(std::function<void()> f);
    /// @brief Called when faults, alarms, events or reports start (true) or stop (false) being lost.
    /// @param f Callback.
    void set_on_overflow(std::function<void(bool lost, uint64_t frames)> f);

    /// @brief Where the names of degraded units in a health report come from.
    /// @param f Returns the names; called while a batch is handled.
    void set_degraded_units(std::function<std::vector<std::string>()> f);

    /// @brief A telemetry batch as the hub decoded it: {"samples":[…],"health":{…}}.
    /// @param payload_json The batch.
    void telemetry(const std::string& payload_json);
    /// @brief A hardware check result, sent as the metric hardware.health.
    /// @param payload_json The result.
    /// @param mono_ns When it was taken; 0 = now.
    void hardware_health(const std::string& payload_json, uint64_t mono_ns);
    /// @brief A fault seen in the kernel log.
    /// @param payload_json The fault.
    /// @param mono_ns When it was seen; 0 = now.
    void fault(const std::string& payload_json, uint64_t mono_ns);
    /// @brief A change of an alarm.
    /// @param payload_json The alarm event.
    /// @param mono_ns When it happened; 0 = now.
    void alarm(const std::string& payload_json, uint64_t mono_ns);
    /// @brief A timeline event.
    /// @param kind Event kind.
    /// @param actor Who caused it.
    /// @param detail_json Its details.
    void event(const std::string& kind, const std::string& actor, const std::string& detail_json);
    /// @brief A command ack, config report or update progress.
    /// @param frame The frame, without seq.
    /// @return True once it is on disk.
    bool report(const zionhq::agent::AgentFrame& frame);

    /// @brief The latest device health, if there is one newer than the last call returned.
    /// @return The report, sent as a live frame: only the latest matters.
    std::optional<zionhq::agent::HealthReport> take_health();

    /// @brief One frame ready to be sent.
    struct Outgoing
    {
        uint64_t seq = 0;                  ///< Its number.
        zionhq::agent::AgentFrame frame;   ///< Complete frame.
    };
    /// @brief Stored frames after @p after_seq.
    ///
    /// Times of frames made in this boot are corrected when the wall clock was
    /// set after they were made.
    /// @param after_seq Last frame already sent on this connection.
    /// @param max_records Most frames returned.
    /// @param max_bytes Approximate limit on their size.
    /// @return The frames, oldest first.
    std::vector<Outgoing> read(uint64_t after_seq, size_t max_records, size_t max_bytes);
    /// @brief HQ stored everything up to @p up_to_seq.
    /// @param epoch Spool epoch HQ named.
    /// @param up_to_seq Last stored frame.
    void ack(const std::string& epoch, uint64_t up_to_seq);
    /// @brief Forget everything: the frames belong to an HQ the device has left.
    /// @return ok(), or the storage error.
    Error reset();
    /// @brief Save the acknowledged mark.
    void flush();
    /// @brief The spool, for status.
    /// @return The spool.
    const HqSpool& spool() const
    {
        return spool_;
    }

  private:
    int64_t unix_ms(uint64_t mono_ns);
    bool store(SpoolClass cls, const zionhq::agent::AgentFrame& frame);
    void note_loss(uint64_t lost);

    TimeSource& ts_;                                    ///< Clock (not owned).
    Logger& log_;                                       ///< Logger (not owned).
    const HqSpoolConfig cfg_;                           ///< Spool location and size.
    HqSpool spool_;                                     ///< Backing store.
    std::mutex mu_;                                     ///< Guards everything below.
    bool open_ = false;                                 ///< open() succeeded.
    bool paired_ = false;                               ///< Telemetry is kept.
    bool failing_ = false;                              ///< The last write failed; logged once.
    bool losing_ = false;                               ///< Protected frames were dropped and the spool is still full.
    uint64_t lost_ = 0;                                 ///< How many since losing_ began.
    std::optional<zionhq::agent::HealthReport> health_; ///< Not sent yet.
    std::function<void()> wake_;                        ///< New frame callback.
    std::function<void(bool, uint64_t)> on_overflow_;   ///< Loss callback.
    std::function<std::vector<std::string>()> degraded_units_;   ///< For health reports.
};

} // namespace istate
} // namespace instr
