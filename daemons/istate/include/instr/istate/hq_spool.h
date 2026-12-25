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
 * @file daemons/istate/include/instr/istate/hq_spool.h
 * @brief Durable queue of frames for HQ: numbered, removed only when HQ has stored them, safe against power loss.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "instr/common/error.h"
#include "instr/common/filesystem.h"
#include "instr/common/timestamps.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief What a spooled frame carries. Only telemetry is dropped to make room for others.
enum class SpoolClass : uint8_t
{
    Telemetry = 0, ///< Dropped first, oldest first.
    Event = 1,     ///< Timeline events.
    Fault = 2,     ///< Faults.
    Alarm = 3,     ///< Alarm changes.
    Report = 4,    ///< Command acks, config reports, update progress.
};
constexpr size_t kSpoolClasses = 5; ///< Number of SpoolClass values.

/// @brief Canonical name of a spool class.
/// @param c Class to name.
/// @return Lowercase name.
const char* spool_class_name(SpoolClass c);

/// @brief Location and size of a spool.
struct HqSpoolConfig
{
    std::string dir;                             ///< Directory owned by the spool.
    uint64_t max_bytes = 64ull * 1024 * 1024;    ///< Limit across all files.
    uint64_t segment_bytes = 256 * 1024;         ///< A file is closed at this size and deleted as a whole.
};

/// @brief Append-only, disk-backed queue with HQ's seq/epoch numbering.
///
/// Every record is flushed before append() returns, so a frame HQ has seen is
/// always on disk here or covered by the acknowledged mark, and a seq is never
/// given to two different frames. Telemetry and the rest are kept in separate
/// files so that dropping telemetry never rewrites anything.
class HqSpool
{
  public:
    /// @brief Bind a spool to a directory.
    /// @param fs Storage backend.
    /// @param cfg Location and size.
    HqSpool(IFileSystem& fs, HqSpoolConfig cfg);

    /// @brief What open() found.
    struct OpenReport
    {
        uint64_t damaged_bytes = 0;   ///< Bytes skipped (a write cut short by power loss).
        bool renumbered = false;      ///< The state file was lost: frames kept under a new epoch.
    };
    /// @brief Read back what is on disk, or create an empty spool.
    /// @param report Optional details.
    /// @return ok(), or the storage error.
    Error open(OpenReport* report = nullptr);

    /// @brief Outcome of an append.
    struct Appended
    {
        uint64_t seq = 0;             ///< Number given to the frame.
        uint64_t lost_protected = 0;  ///< Faults, alarms, events or reports dropped for space.
    };
    /// @brief Store one frame.
    ///
    /// When full, the oldest telemetry goes first. Other classes are dropped,
    /// oldest first, only once no telemetry is left, and never for telemetry.
    /// @param cls Frame class.
    /// @param payload Serialized frame without seq and epoch.
    /// @param at When the frame was produced.
    /// @return Its number, or why it could not be stored.
    Result<Appended> append(SpoolClass cls, const std::string& payload, const Stamp& at);

    /// @brief One stored frame.
    struct Entry
    {
        uint64_t seq = 0;                        ///< Frame number.
        SpoolClass cls = SpoolClass::Telemetry;  ///< Frame class.
        uint64_t mono_ns = 0;                    ///< Monotonic time when produced.
        int64_t wall_ns = 0;                     ///< Wall clock when produced, right or wrong.
        uint64_t boot = 0;                       ///< boot_tag() of the boot that produced it.
        std::string payload;                     ///< Serialized frame.
    };
    /// @brief Frames after @p after_seq that HQ has not acknowledged, in order.
    /// @param after_seq Last frame already sent on this connection.
    /// @param max_records Most frames returned.
    /// @param max_bytes Stop once this many payload bytes are collected.
    /// @return The frames.
    std::vector<Entry> read(uint64_t after_seq, size_t max_records, size_t max_bytes);

    /// @brief HQ has stored everything up to @p up_to_seq.
    /// @param epoch Epoch named by HQ; another one is ignored.
    /// @param up_to_seq Last stored frame.
    /// @return ok(), or InvalidArgument for a number never sent.
    Error ack(const std::string& epoch, uint64_t up_to_seq);

    /// @brief Drop everything and start a new epoch.
    /// @return ok(), or the storage error.
    Error reset();
    /// @brief Save the acknowledged mark so that a restart does not send those frames again.
    /// @return ok(), or the storage error.
    Error flush();

    /// @brief Current epoch.
    std::string epoch() const;
    /// @brief Highest number given out.
    uint64_t last_seq() const;
    /// @brief Highest number HQ has acknowledged.
    uint64_t acked_seq() const;
    /// @brief Frames waiting for an ack.
    uint64_t pending() const;
    /// @brief Bytes on disk.
    uint64_t bytes() const;
    /// @brief Frames dropped for space since the epoch began, per class.
    std::array<uint64_t, kSpoolClasses> dropped() const;

    /// @brief Short fingerprint of a boot id, stored with each frame.
    /// @param boot_id Boot id.
    /// @return The fingerprint.
    static uint64_t boot_tag(const std::string& boot_id);

  private:
    /// @brief One waiting record's place in the queue.
    struct Mark
    {
        uint64_t seq;   ///< Frame number.
        SpoolClass cls; ///< Frame class.
    };
    /// @brief One file.
    struct Segment
    {
        std::string path;         ///< File path.
        uint64_t bytes = 0;       ///< File size.
        uint64_t last_seq = 0;    ///< Highest number in it.
        std::deque<Mark> waiting; ///< Unacknowledged records.
    };
    /// @brief The files of one stream, oldest first.
    struct Stream
    {
        const char* prefix;           ///< File name prefix.
        std::deque<Segment> segments; ///< Files.
        bool open_tail = false;       ///< The last segment may be appended to.
        std::string cached_path;      ///< Segment held in cache.
        std::string cache;            ///< Its contents.
    };
    Stream& stream_of(SpoolClass c)
    {
        return c == SpoolClass::Telemetry ? telemetry_ : protected_;
    }
    /// @brief What the accessors answer.
    struct Counters
    {
        std::string epoch;       ///< Current epoch.
        uint64_t last_seq = 0;   ///< Highest number given out.
        uint64_t acked = 0;      ///< Highest number acknowledged.
        uint64_t pending = 0;    ///< Frames waiting for an ack.
        uint64_t bytes = 0;      ///< Bytes on disk.
        std::array<uint64_t, kSpoolClasses> dropped{}; ///< Drops per class.
    };
    /// @brief One operation on the files: holds mu_, and shows the outcome before it lets go.
    struct Work
    {
        HqSpool& spool;                    ///< The spool.
        std::lock_guard<std::mutex> lk;    ///< Its lock.
        explicit Work(HqSpool& s) : spool(s), lk(s.mu_)
        {
        }
        ~Work()
        {
            spool.publish();
        }
    };
    void publish();
    Counters counters() const;
    Error load_state(bool* found);
    Error save_state();
    Error drop_oldest(Stream& s, uint64_t* lost);
    void trim_acked(Stream& s);
    Result<Appended> append_locked(SpoolClass cls, const std::string& payload, uint64_t mono_ns, int64_t wall_ns, uint64_t boot);
    Error write_record(Stream& s, const std::string& record, uint64_t seq, SpoolClass cls);
    bool collect(Stream& s, uint64_t after_seq, size_t max_records, size_t max_bytes, std::vector<Entry>* out);

    mutable std::mutex seen_mu_;                   ///< Guards seen_; never held during a file operation.
    Counters seen_;                                ///< As of the last finished operation.
    std::mutex mu_;                                ///< Guards everything below, also while it waits for the disk.
    IFileSystem& fs_;                              ///< Storage backend.
    HqSpoolConfig cfg_;                            ///< Location and size.
    bool opened_ = false;                          ///< open() succeeded.
    std::string epoch_;                            ///< Current epoch.
    uint64_t last_seq_ = 0;                        ///< Highest number given out.
    uint64_t acked_ = 0;                           ///< Highest number acknowledged.
    uint64_t saved_acked_ = 0;                     ///< acked_ as last saved.
    uint64_t bytes_ = 0;                           ///< Bytes on disk.
    std::array<uint64_t, kSpoolClasses> dropped_{}; ///< Drops per class.
    Stream telemetry_{"t-", {}, false, "", ""};    ///< Droppable frames.
    Stream protected_{"p-", {}, false, "", ""};    ///< Everything else.
};

} // namespace istate
} // namespace instr
