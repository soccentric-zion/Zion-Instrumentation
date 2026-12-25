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
 * @file lib/platform/include/instr/platform/native.h
 * @brief native platform implementation
 *
 * Reads standard Linux interfaces (sysfs/procfs, boot
 * counters) that are common across the nine targets; board-specific device
 * topology comes from descriptors, never from code (R9). Units
 * are only changed when mutation_allowed() says so, so the
 * same binary is safe in CI and on a laptop.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "instr/common/json.h"
#include "instr/common/process.h"
#include "instr/platform/platform.h"

namespace instr
{
/// @brief Platform abstraction: board and hardware access behind IPlatform (REQ §5).
namespace platform
{

/// @brief True when this process runs on a device and may reconfigure it.
///
/// A relocated root is a test or a build host and is never changed. On the real
/// root it is on by default; INSTR_APPLY_NETWORK=0 turns it off.
///
/// @param root Root directory the daemon was started with; "" or "/" is the real one.
/// @return True when changes are allowed.
bool mutation_allowed(const std::string& root);

/// @brief Native (real-board) platform implementation reading /proc, /sys, SMART and U-Boot env.
class NativePlatform : public IPlatform
{
  public:
    /// @brief Tear down open descriptors (kmsg follow).
    /// @return Tear down open descriptors (kmsg follow).
    ~NativePlatform() override;
    /// @brief Construct the platform rooted at @p sysroot ("/" on a device).
    explicit NativePlatform(std::string sysroot = "/");

    /// @brief Test seam: redirect file reads to a fixture directory.
    /// @param root Directory to read files under.
    void set_sysroot(const std::string& root)
    {
        sysroot_ = root;
    }

    /// @brief Allow changes to systemd units; off until make_platform() turns it on.
    /// @param on True on a real device.
    void set_mutations(bool on)
    {
        mutations_ = on;
    }

/// @brief Factory identity for first-boot key generation (REQ §6.2).
/// @return The factory identity, or an error when the board carries none.
    Result<FactoryIdentity> read_factory_identity() override;
    /// @brief The system's current hostname.
    std::string hostname() const override;
    /// @brief True when the CSPRNG is seeded and safe for key generation.
    /// @return True when the CSPRNG is seeded.
    bool entropy_available() override;
/// @brief All storage devices with wear/health data.
/// @return Storage devices with wear/health data.
    std::vector<StorageDevice> storage_devices() override;
/// @brief Partition topology including mount points and usage (§5).
/// @return Partition topology.
    std::vector<Partition> partitions() override;
    /// @brief Memory pressure snapshot.
    /// @return The memory snapshot.
    MemInfo memory_info() override;
    /// @brief CPU utilisation and frequency snapshot.
    /// @return The CPU snapshot.
    CpuSnapshot cpu_snapshot() override;
    /// @brief One-minute load average.
    /// @return One-minute load average.
    double load_average_1m() override;
    /// @brief Total process count.
    /// @return Total process count.
    uint32_t process_count() override;
    /// @brief Uptime in seconds.
    /// @return Uptime in seconds.
    uint64_t uptime_s() override;
    /// @brief Number of boots recorded.
    /// @return Recorded boot count.
    uint32_t boot_count() override;
    /// @brief True when the previous shutdown was clean.
    /// @return True when the previous shutdown was clean.
    bool last_shutdown_clean() override;
/// @brief Thermal zone readings.
/// @return Thermal zone readings.
    std::vector<ThermalZone> thermal_zones() override;
/// @brief Power source readings.
/// @return Power source readings.
    std::vector<PowerSource> power_sources() override;
    /// @brief True when a time source is currently disciplined.
    /// @return True when a source is disciplined.
    bool time_locked() override;
/// @brief Which time sources this board has, and their state (§5, §7.1).
/// @return Time-source inventory with state.
    std::vector<TimeSourceInfo> time_sources() override;
/// @brief Enumerate network interfaces.
/// @return Network interface states.
    std::vector<IfaceInfo> interfaces() override;
/// @brief Drive a GPIO line (Hardware daemon only, R7).
/// @param line GPIO line number.
/// @param value Value to drive.
    /// @return ok(), or the error encountered.
    Error gpio_set(int line, bool value) override;
/// @brief Read a GPIO line.
/// @param line GPIO line number.
/// @return The line state, or an error.
    Result<bool> gpio_get(int line) override;
/// @brief Set an LED steady on/off.
/// @param name LED name.
/// @param on True to light the LED.
    /// @return ok(), or the error encountered.
    Error led_set(const std::string& name, bool on) override;
/// @brief Blink an LED with the given duty cycle.
/// @param name LED name.
/// @param on_ms On duration in ms.
/// @param off_ms Off duration in ms.
/// @param repeats Number of blinks.
    /// @return ok(), or the error encountered.
    Error led_blink(const std::string& name, int on_ms, int off_ms, int repeats) override;
/// @brief Power-cycle a USB port.
/// @param port USB port to power-cycle.
    /// @return ok(), or the error encountered.
    Error usb_reset(const std::string& port) override;
/// @brief Run a CAN loopback health check on @p iface.
/// @param iface CAN interface to test.
/// @return True when the loopback passes, or an error.
    Result<bool> can_loopback_test(const std::string& iface) override;
/// @brief Send one CAN frame on @p iface.
/// @param iface CAN interface.
/// @param frame Frame to send.
    /// @return ok(), or the error encountered.
    Error can_send(const std::string& iface, const CanFrame& frame) override;
/// @brief Drain up to @p max_frames frames buffered since the previous call.
/// @param iface CAN interface.
/// @param max_frames Maximum frames returned.
/// @return Buffered frames, or an error.
    Result<std::vector<CanFrame>> can_recv(const std::string& iface, size_t max_frames) override;
/// @brief Send a control command to a display.
/// @param cmd Display command.
/// @param arg Command argument.
    /// @return ok(), or the error encountered.
    Error display_control(const std::string& cmd, const std::string& arg) override;
/// @brief Probe display presence/capability.
/// @return Probe result text, or an error.
    Result<std::string> display_probe() override;
/// @brief Start a systemd unit (istate requests, REQ §7.1).
/// @param unit systemd unit to start.
    /// @return ok(), or the error encountered.
    Error unit_start(const std::string& unit) override;
/// @brief Stop a systemd unit.
/// @param unit systemd unit to stop.
    /// @return ok(), or the error encountered.
    Error unit_stop(const std::string& unit) override;
/// @brief Restart a systemd unit.
/// @param unit systemd unit to restart.
    /// @return ok(), or the error encountered.
    Error unit_restart(const std::string& unit) override;
/// @brief Query whether a unit is active.
/// @param unit systemd unit to query.
/// @return True when active, or an error.
    Result<bool> unit_active(const std::string& unit) override;
    /// @copydoc IPlatform::kernel_log_lines
    /// @param from_start True for boot backfill; false to follow with new lines only.
    /// @return Kernel log lines, or an error.
    Result<std::vector<std::string>> kernel_log_lines(bool from_start) override;
/// @brief Application log sink / journal access for LogManager.
/// @param unit Unit whose journal to read.
/// @param max_lines Maximum lines returned.
/// @return Log lines, or an error.
    Result<std::vector<std::string>> journal_lines(const std::string& unit, size_t max_lines) override;
    /// @brief Measured-boot attestation state (§10).
    /// @return Measured-boot attestation state (§10).
    MeasuredBootState measured_boot() override;
/// @brief Directory coredumps are written to.
/// @return The coredump directory path.
    std::string coredump_dir() override
    {
        return "/var/lib/instrumentation/coredumps";
    }
/// @brief Human-readable platform name ("native" / "simulated" / board name).
/// @return The platform name ("native" / "simulated" / board name).
    std::string platform_name() override
    {
        return "native";
    }

  private:
    // Kernel-log follow state: one long-lived /dev/kmsg descriptor so that
    // polling returns only new records (see kernel_log_lines).
    /// @brief Open the long-lived /dev/kmsg follow descriptor.
    /// @return True when the condition holds; false otherwise.
    bool open_follow_fd();
    /// @brief Read up to @p max_lines kernel messages from @p fd into @p out.
    /// @param fd Descriptor to read from.
    /// @param out Receives the lines.
    /// @param max_lines Maximum lines to read.
    static void read_kmsg_into(int fd, std::vector<std::string>* out, int max_lines);
    std::mutex kmsg_mu_; ///< Serialises /dev/kmsg follow access.
    int kmsg_follow_fd_ = -1; ///< Long-lived /dev/kmsg descriptor (-1 closed).

    /// @brief The journal of one unit, followed by a journalctl that keeps running.
    struct JournalFollow
    {
        std::unique_ptr<FollowedProcess> process; ///< Null when it ended; started again after a pause.
        std::chrono::steady_clock::time_point started; ///< Last start.
        std::chrono::steady_clock::time_point asked; ///< Last call for this unit.
        std::deque<std::string> lines; ///< The last lines.
    };
    std::mutex journal_mu_; ///< Guards journals_.
    std::map<std::string, JournalFollow> journals_; ///< Followed units.

    /// @brief Enrich a device with SMART / NVMe health where it is exposed.
    /// @param d Device to enrich with SMART/NVMe health.
    void read_smart(StorageDevice* d);
    /// @brief One answer of smartctl.
    struct SmartReading
    {
        uint64_t bytes = 0; ///< Capacity of the disk that was asked.
        std::chrono::steady_clock::time_point at; ///< When it was asked.
        std::string json; ///< The answer; empty when there was none.
    };
    std::mutex smart_mu_; ///< Guards smart_.
    std::map<std::string, SmartReading> smart_; ///< Last answer per disk.

    /// @brief Read a file under the sysroot.
    /// @param path File to read under the sysroot.
    /// @return File contents, or an error.
    Result<std::string> read_file(const std::string& path);
    /// @brief List a directory under the sysroot.
    /// @param path Directory to list under the sysroot.
    /// @return Entry names.
    std::vector<std::string> list_dir(const std::string& path);
    /// @brief True when a path exists under the sysroot (never reads it).
    /// @param path Path to test.
    /// @return True when it exists.
    bool path_exists(const std::string& path) const;
    /// @brief True when this process may start, stop and restart units.
    /// @return True when INSTR_UNIT_CONTROL=1 or network application is on.
    bool unit_control_enabled() const;
    /// @brief Ask systemd to act on a unit, without waiting for the job.
    /// @param verb systemctl verb.
    /// @param unit Unit name.
    /// @return ok() once systemd accepted the job.
    Error unit_job(const std::string& verb, const std::string& unit);
    /// @brief True when systemd units may be changed.
    /// @return See set_mutations().
    bool apply_enabled() const;

    std::string sysroot_; ///< File-access root ("/" on device).
    bool mutations_ = false; ///< See set_mutations().
};

} // namespace platform
} // namespace instr
