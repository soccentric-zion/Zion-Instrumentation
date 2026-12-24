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
 * @file daemons/networkd/include/instr/networkd/applier.h
 * @brief Brings a settings document into force: files in /run, then the services that read them
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "instr/networkd/settings.h"

namespace instr
{
namespace networkd
{

/// @brief Outcome of a command.
struct CommandOutput
{
    int rc = -1;          ///< Exit code; -1 when it did not start, 124 on timeout.
    std::string text;     ///< Combined output, bounded.
};

/// @brief Runs a program. Arguments go to it as they are, never through a shell.
class CommandRunner
{
  public:
    virtual ~CommandRunner() = default;
    /// @brief Run a program and wait for it.
    /// @param argv Program and arguments.
    /// @return Exit code and output.
    virtual CommandOutput run(const std::vector<std::string>& argv) = 0;
};

/// @brief Runs programs of the system.
class ProcessRunner : public CommandRunner
{
  public:
    /// @brief Set the time limit.
    /// @param timeout_s Seconds before a program is killed.
    explicit ProcessRunner(double timeout_s = 10.0) : timeout_s_(timeout_s)
    {
    }
    CommandOutput run(const std::vector<std::string>& argv) override;

  private:
    double timeout_s_;    ///< Limit per command.
};

/// @brief Puts settings into force.
class IApplier
{
  public:
    virtual ~IApplier() = default;
    /// @brief Apply a document. Repeating it with the same input changes nothing.
    /// @param s Valid settings.
    /// @param ssh_open True while SSH accepts connections.
    /// @return What went wrong; empty on success. Independent parts are applied even when another part fails.
    virtual std::vector<std::string> apply(const settings::Settings& s, bool ssh_open) = 0;
    /// @brief Public key per WireGuard tunnel of the last apply.
    virtual std::map<std::string, std::string> public_keys() const = 0;
    /// @brief "system", or "recorded" when nothing on this machine is changed.
    virtual std::string mode() const = 0;
};

/// @brief Used on the simulated platform and in tests: remembers what it was given.
class RecordingApplier : public IApplier
{
  public:
    std::vector<std::string> apply(const settings::Settings& s, bool ssh_open) override
    {
        ssh_open_.push_back(ssh_open);
        applied_.push_back(s);
        return {};
    }
    std::map<std::string, std::string> public_keys() const override
    {
        return {};
    }
    std::string mode() const override
    {
        return "recorded";
    }
    /// @brief Every document given to apply().
    const std::vector<settings::Settings>& applied() const
    {
        return applied_;
    }
    /// @brief The ssh_open argument of every apply().
    const std::vector<bool>& ssh_open() const
    {
        return ssh_open_;
    }

  private:
    std::vector<settings::Settings> applied_;   ///< Documents, in order.
    std::vector<bool> ssh_open_;                ///< SSH state, in order.
};

/// @brief Applies settings to this machine through systemd-networkd, nftables, wpa_supplicant, hostapd, chrony, sshd, hostnamed and timedated.
class SystemApplier : public IApplier
{
  public:
    /// @brief Bind to a root directory and a command runner.
    /// @param root Prefix of every path; "" on a device.
    /// @param runner Runs the commands.
    SystemApplier(std::string root, CommandRunner& runner) : root_(std::move(root)), runner_(runner)
    {
    }
    std::vector<std::string> apply(const settings::Settings& s, bool ssh_open) override;
    std::map<std::string, std::string> public_keys() const override
    {
        return public_keys_;
    }
    std::string mode() const override
    {
        return "system";
    }
    /// @brief How long to wait for a new interface before asking systemd-networkd again.
    /// @param s Seconds.
    void set_link_wait_s(double s)
    {
        link_wait_s_ = s;
    }
    /// @brief How long to wait for hostnamed and timedated, which start on demand and slowly on a busy boot.
    /// @param s Seconds.
    /// @param pause_s Pause between two attempts.
    void set_service_wait_s(double s, double pause_s)
    {
        service_wait_s_ = s;
        service_pause_s_ = pause_s;
    }

  private:
    using Files = std::map<std::string, settings::File>;

    std::map<std::string, std::string> load_wireguard_keys(settings::Settings* s);
    void apply_firewall(const settings::File& file);
    void apply_network(const settings::Settings& s, const Files& wanted);
    void apply_wifi(const Files& wanted);
    void apply_ssh(const Files& wanted, bool ssh_open);
    void apply_time(const settings::Settings& s, const Files& wanted);
    void apply_hostname(const settings::Settings& s);

    /// @brief Make the generated files of a directory match; returns the names that changed or went away.
    std::vector<std::string> sync(const std::string& dir, const std::string& prefix, const std::string& suffix, const Files& wanted);
    bool write(const std::string& path, const settings::File& f);
    std::string read(const std::string& path) const;
    std::vector<std::string> list(const std::string& dir) const;
    bool link_exists(const std::string& name) const;
    bool wait_for_link(const std::string& name) const;
    bool command(const std::vector<std::string>& argv);
    void call_service(const std::string& what, const std::vector<std::string>& argv);

    std::string root_;                                 ///< Path prefix.
    CommandRunner& runner_;                            ///< Runs the commands.
    double link_wait_s_ = 3.0;                         ///< Patience for a new interface.
    double service_wait_s_ = 60.0;                     ///< Patience for a service that starts on demand.
    double service_pause_s_ = 1.0;                     ///< Between two attempts.
    bool unsure_ = true;                               ///< Files may not be in force: just started, or the last apply failed.
    std::vector<std::string> errors_;                  ///< Problems of the current apply.
    std::map<std::string, std::string> public_keys_;   ///< Tunnel name → public key.
};

} // namespace networkd
} // namespace instr
