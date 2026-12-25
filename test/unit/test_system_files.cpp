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
 * @file test/unit/test_system_files.cpp
 * @brief The shipped system files are coherent (REQ §13, §10, §7.1).
 *
 * The repo carries everything the image needs — units, sysusers, tmpfiles,
 * udev. None of it is exercised by building, so a duplicated section, a
 * missing user or a startup order that contradicts the orchestrator survives
 * until someone flashes a board. These are the checks that catch that in CI.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#include <gtest/gtest.h>

#include "instr/istate/orchestrator.h"

using namespace instr;

namespace
{

const char* kDaemons[] = {"istate", "networkd", "monitord", "hardware", "faults", "alarms", "logmanager", "telemetry", "ota", "backup"};

/// @brief Read a system/systemd file.
/// @param p File to read.
/// @return The file contents.
std::string slurp(const std::string& p)
{
    std::ifstream f(p);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
/// @brief Path of a daemon's systemd unit file.
/// @param d Daemon name.
/// @return The daemon's unit file path.
std::string unit(const std::string& d)
{
    return slurp(std::string(REPO_ROOT) + "/system/systemd/instr-" + d + ".service");
}
/// @brief Count occurrences of a substring.
/// @param hay Text to search.
/// @param needle Substring to count.
/// @return Number of occurrences.
size_t count_of(const std::string& hay, const std::string& needle)
{
    size_t n = 0, pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos)
    {
        ++n;
        pos += needle.size();
    }
    return n;
}

} // namespace

/// @brief Every daemon has a systemd unit (packaging completeness).
TEST(SystemFiles, EveryDaemonHasAUnit)
{
    for (const char* d : kDaemons) EXPECT_FALSE(unit(d).empty()) << d;
}

/// @brief Each unit file declares exactly one [Service] section.
TEST(SystemFiles, UnitsHaveExactlyOneServiceSection)
{
    // A repeated [Service] header is legal to systemd but hides edits: a
    // directive added under the first copy sits above the second and reads as
    // dead. Nine of these shipped with an empty duplicate.
    for (const char* d : kDaemons) EXPECT_EQ(count_of(unit(d), "[Service]"), 1u) << d << " has a duplicated [Service] section";
}

/// @brief Every daemon runs as its own unprivileged user (least privilege, §12).
TEST(SystemFiles, EveryDaemonRunsAsItsOwnUnprivilegedUser)
{
    // §10: each daemon unprivileged and confined.
    const std::string users = slurp(std::string(REPO_ROOT) + "/system/sysusers.d/instrumentation.conf");
    for (const char* d : kDaemons)
    {
        const std::string u = std::string("instr-") + d;
        EXPECT_NE(unit(d).find("User=" + u), std::string::npos) << d << " does not run as " << u;
        EXPECT_NE(users.find("u " + u + " "), std::string::npos) << u << " is not declared in sysusers.d";
        EXPECT_NE(unit(d).find("NoNewPrivileges=yes"), std::string::npos) << d;
        EXPECT_NE(unit(d).find("ProtectSystem=strict"), std::string::npos) << d;
    }
}

/// @brief Only the web UI's user is let in to the Configuration API socket.
TEST(SystemFiles, ConfigurationPeerIsAdmittedByGroup)
{
    // configuration.sock is instr-istate:instr-config 0660: the web UI's user
    // reaches it through that group, and no daemon is a member.
    const std::string users = slurp(std::string(REPO_ROOT) + "/system/sysusers.d/instrumentation.conf");
    EXPECT_NE(users.find("\ng instr-config "), std::string::npos);
    EXPECT_NE(users.find("\nm webconfig instr-config\n"), std::string::npos);
    EXPECT_EQ(count_of(users, " instr-config\n"), 1u) << "someone else is in instr-config";
    // The ota spoke, and not istate, is a client of Zion-OTA-Agent.
    EXPECT_NE(users.find("\nm instr-ota zion-ota\n"), std::string::npos);
    EXPECT_EQ(count_of(users, " zion-ota\n"), 1u);
}

/// @brief istate can chown spoke sockets to each daemon user (§3.1 socket handover).
TEST(SystemFiles, IstateCanChownSpokeSockets)
{
    // Socket permissions enforce the call graph (§3.1, §10). istate hands each
    // socket to its spoke's user, which needs CAP_CHOWN. An empty bounding set
    // silently disables the entire mechanism.
    const std::string u = unit("istate");
    EXPECT_NE(u.find("AmbientCapabilities=CAP_CHOWN"), std::string::npos);
    EXPECT_NE(u.find("CapabilityBoundingSet=CAP_CHOWN"), std::string::npos);
    // ... and nothing more than that: istate requests unit changes through
    // systemd rather than performing privileged operations itself (§7.1).
    EXPECT_EQ(u.find("CAP_SYS_ADMIN"), std::string::npos);
}

/// @brief Ambient capabilities are granted only to the units that need them.
TEST(SystemFiles, CapabilitiesAreGrantedOnlyWhereRequired)
{
    // §10: "capabilities granted only where genuinely required".
    EXPECT_NE(unit("networkd").find("CAP_NET_ADMIN"), std::string::npos);
    // The others get nothing at all; ota only talks to Zion-OTA-Agent.
    for (const char* d : {"monitord", "hardware", "faults", "alarms", "telemetry", "logmanager", "ota", "backup"})
    {
        EXPECT_NE(unit(d).find("\nCapabilityBoundingSet=\n"), std::string::npos) << d;
        EXPECT_EQ(unit(d).find("AmbientCapabilities=CAP_"), std::string::npos) << d << " is granted a capability it should not need";
    }
}

/// @brief Unit After=/Wants= ordering matches the orchestrator's declared startup order (§7.1).
TEST(SystemFiles, UnitOrderingMatchesTheDeclaredStartupOrder)
{
    // §7.1 declares istate → faults, monitord, hardware → alarms, logmanager,
    // telemetry → networkd → ota, backup. The orchestrator knows it; the units
    // must agree, or systemd starts everything at once and the observation
    // daemons miss the boot window they exist to capture.
    const auto& order = istate::startup_order();
    std::map<std::string, size_t> rank;
    for (size_t i = 0; i < order.size(); ++i) rank[order[i]] = i;

    for (const auto& kv : istate::dependency_edges())
    {
        const std::string u = unit(kv.first);
        if (u.empty()) continue;
        for (const auto& dep : kv.second)
        {
            // Each declared dependency edge is expressed as an After= in the unit.
            EXPECT_NE(u.find("instr-" + dep + ".service"), std::string::npos) << kv.first << " must be ordered after " << dep;
        }
    }
    // Everything is ordered after the hub.
    for (const char* d : kDaemons)
    {
        if (std::string(d) == "istate") continue;
        EXPECT_NE(unit(d).find("After="), std::string::npos) << d << " has no ordering at all";
    }
}

/// @brief The runtime directory is declared exactly once (no double tmpfiles ownership).
TEST(SystemFiles, RunDirectoryIsDeclaredExactlyOnce)
{
    const std::string t = slurp(std::string(REPO_ROOT) + "/system/tmpfiles.d/instrumentation.conf");
    size_t decls = 0;
    std::istringstream in(t);
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#') continue;
        if (line.find("/run/instrumentation") != std::string::npos) ++decls;
    }
    EXPECT_EQ(decls, 1u) << "contradictory tmpfiles entries for the same path:\n" << t;
    // Sticky and group-writable: every daemon binds its own control socket
    // here, and none can remove another's.
    EXPECT_NE(t.find("\nD /run/instrumentation 1775 instr-istate instr -\n"), std::string::npos);
}

/// @brief Each daemon has one private state directory, owned by its own user.
TEST(SystemFiles, PersistentStateIsPrivatePerDaemon)
{
    const std::string t = slurp(std::string(REPO_ROOT) + "/system/tmpfiles.d/instrumentation.conf");
    EXPECT_NE(t.find("\nd /pst/state 0755 root instr -\n"), std::string::npos);
    std::map<std::string, std::string> dirs = {{"/pst/system", "istate"}, {"/pst/factory", "istate"}, {"/pst/backup", "backup"}};
    for (const std::string d : kDaemons) dirs["/pst/state/" + (d == "logmanager" ? std::string("logs") : d)] = d;
    for (const auto& kv : dirs)
    {
        EXPECT_NE(t.find("\nd " + kv.first + " 0700 instr-" + kv.second + " instr -\n"), std::string::npos) << kv.first;
        // Files already there are repaired too: 0600, and owned by today's uid.
        EXPECT_NE(t.find("\nZ " + kv.first + " ~0700 instr-" + kv.second + " instr -\n"), std::string::npos) << kv.first;
    }
}

/// @brief udev rules grant the hardware daemon exactly the devices it drives.
TEST(SystemFiles, UdevGrantsHardwareTheDevicesItDrives)
{
    // §13: udev rules where device access requires them (R7: the Hardware
    // daemon is the only hardware writer, so it is the only one named).
    const std::string u = slurp(std::string(REPO_ROOT) + "/system/udev/70-instrumentation.rules");
    for (const char* sub : {"gpio", "leds", "usb"}) EXPECT_NE(u.find("SUBSYSTEM==\"" + std::string(sub) + "\""), std::string::npos) << "no udev rule covering " << sub;
    // systemd alone holds /dev/watchdog; nobody else gets access to it.
    EXPECT_EQ(u.find("KERNEL==\"watchdog"), std::string::npos);
}

/// @brief A slow hub can never leave a spoke permanently failed.
TEST(SystemFiles, SpokesNeverHitAStartLimit)
{
    for (const char* d : kDaemons)
    {
        const std::string u = unit(d);
        EXPECT_NE(u.find("\nRestart=always\n"), std::string::npos) << d;
        EXPECT_NE(u.find("\nRequiresMountsFor=/pst\n"), std::string::npos) << d;
        if (std::string(d) == "istate") continue;
        EXPECT_NE(u.find("\nStartLimitIntervalSec=0\n"), std::string::npos) << d;
    }
}

/// @brief The shipped units apply changes; nothing else turns that on.
TEST(SystemFiles, DeviceMutationIsOnInTheShippedUnits)
{
    EXPECT_NE(unit("istate").find("\nEnvironment=INSTR_UNIT_CONTROL=1\n"), std::string::npos);
    EXPECT_NE(unit("networkd").find("\nEnvironment=INSTR_APPLY_NETWORK=1\n"), std::string::npos);
}

/// @brief istate has a service watchdog, and failure to recover ends in a reboot.
TEST(SystemFiles, IstateHasAServiceWatchdog)
{
    const std::string u = unit("istate");
    EXPECT_NE(u.find("\nWatchdogSec="), std::string::npos);
    EXPECT_NE(u.find("\nStartLimitAction=reboot\n"), std::string::npos);
}

/// @brief The root half of a factory reset: identity stays, everything else goes, links are not followed.
TEST(FactoryReset, KeepsTheIdentityAndClearsTheRest)
{
    namespace fs = std::filesystem;
    char tmpl[] = "/tmp/instr-reset-XXXXXX";
    const std::string top = ::mkdtemp(tmpl), pst = top + "/pst";
    auto put = [](const std::string& p) {
        fs::create_directories(fs::path(p).parent_path());
        std::ofstream(p) << "x";
    };
    const std::string script = std::string(REPO_ROOT) + "/system/libexec/instr-factory-reset " + pst;
    const std::vector<std::string> kept = {"/factory/identity/identity.yaml", "/factory/backup.key", "/machine-id", "/ssh/ssh_host_ed25519_key"};
    const std::vector<std::string> cleared = {"/system/istate/hq-link.yaml", "/system/.schema-version", "/system/.defaults", "/system/a b/c", "/webconfig/accounts.db", "/webconfig/.secret", "/webconfig/..odd", "/webconfig/setup-code", "/backup/backup-1.abk", "/state/istate/audit.log", "/state/logs/.x/y"};
    for (const auto& v : {kept, cleared})
        for (const auto& p : v) put(pst + p);
    put(top + "/outside/file");
    fs::create_directory_symlink(top + "/outside", pst + "/webconfig/link");
    fs::create_directory_symlink(top + "/outside", pst + "/state/link");
    fs::create_symlink("/nowhere", pst + "/system/dangling");

    ASSERT_EQ(std::system(script.c_str()), 0);
    for (const auto& p : cleared) EXPECT_TRUE(fs::exists(pst + p)) << p << " went without an order";

    put(pst + "/system/.factory-reset");
    ASSERT_EQ(std::system(script.c_str()), 0);
    for (const auto& p : kept) EXPECT_TRUE(fs::exists(pst + p)) << p;
    for (const char* d : {"/system", "/webconfig", "/backup", "/state/istate", "/state/logs"}) EXPECT_TRUE(fs::is_directory(pst + d) && fs::is_empty(pst + d)) << d;
    EXPECT_TRUE(fs::exists(top + "/outside/file"));
    fs::remove_all(top);
}

/// @brief The root half of a system reset: every daemon's state goes; pairing, accounts and backups stay.
TEST(SystemReset, KeepsThePairingAndClearsTheRest)
{
    namespace fs = std::filesystem;
    char tmpl[] = "/tmp/instr-reset-XXXXXX";
    const std::string top = ::mkdtemp(tmpl), pst = top + "/pst";
    auto put = [](const std::string& p) {
        fs::create_directories(fs::path(p).parent_path());
        std::ofstream(p) << "x";
    };
    const std::string script = std::string(REPO_ROOT) + "/system/libexec/instr-factory-reset " + pst;
    const std::vector<std::string> kept = {"/factory/device-id", "/machine-id", "/webconfig/accounts.db", "/backup/backup-1.abk", "/system/istate/hq-link.yaml", "/system/istate/hq-link.yaml.checksum", "/system/istate/hq-link.yaml.bak", "/system/istate/hq-link.yaml.bak.checksum", "/state/istate/hq-commands.json", "/state/networkd/wireguard-wg0.key"};
    std::vector<std::string> cleared = {"/system/.schema-version", "/system/.defaults", "/system/istate/config.yaml", "/system/istate/hq-link.yaml.tmp", "/system/networkd/hq-link.yaml", "/system/istate/.change", "/state/istate/audit.log", "/state/istate/hq-config.json", "/state/networkd/leases", "/state/ota/hq-commands.json", "/state/logs/.x/y", "/state/a b/c"};
    for (const char* d : kDaemons) cleared.push_back("/state/" + std::string(d) + "/some/file");
    for (const auto& v : {kept, cleared})
        for (const auto& p : v) put(pst + p);
    put(top + "/outside/file");
    fs::create_directory_symlink(top + "/outside", pst + "/state/link");
    put(pst + "/system/.system-reset");
    ASSERT_EQ(std::system(script.c_str()), 0);
    for (const auto& p : kept) EXPECT_TRUE(fs::exists(pst + p)) << p;
    for (const auto& p : cleared) EXPECT_FALSE(fs::exists(pst + p)) << p;
    for (const char* d : kDaemons) EXPECT_TRUE(fs::is_directory(pst + "/state/" + d)) << d;
    EXPECT_TRUE(fs::exists(top + "/outside/file"));
    EXPECT_FALSE(fs::exists(pst + "/system/.system-reset"));
    EXPECT_TRUE(fs::exists(pst + "/system/.system-reset-done"));
    fs::remove_all(top);
}

/// @brief What cannot be cleared is an error, and the order stays for the next start.
TEST(SystemReset, IsNotDoneWhileSomethingIsLeft)
{
    namespace fs = std::filesystem;
    if (::geteuid() == 0) GTEST_SKIP() << "root may delete everything";
    char tmpl[] = "/tmp/instr-reset-XXXXXX";
    const std::string top = ::mkdtemp(tmpl), pst = top + "/pst";
    fs::create_directories(pst + "/system");
    fs::create_directories(pst + "/state/logs");
    std::ofstream(pst + "/state/logs/a") << "x";
    fs::permissions(pst + "/state/logs", fs::perms::owner_read | fs::perms::owner_exec);
    const std::string script = std::string(REPO_ROOT) + "/system/libexec/instr-factory-reset " + pst + " 2>/dev/null";
    for (const char* order : {".system-reset", ".factory-reset"})
    {
        std::ofstream(pst + "/system/" + order) << "x";
        EXPECT_NE(std::system(script.c_str()), 0) << order;
        EXPECT_TRUE(fs::exists(pst + "/system/" + order));
        EXPECT_FALSE(fs::exists(pst + "/system/.system-reset-done"));
    }
    fs::permissions(pst + "/state/logs", fs::perms::owner_all);
    fs::remove_all(top);
}

/// @brief The reset runs before every daemon and before the web UI.
TEST(FactoryReset, UnitRunsFirst)
{
    const std::string u = slurp(std::string(REPO_ROOT) + "/system/systemd/instr-factory-reset.service");
    for (const char* d : kDaemons) EXPECT_NE(u.find("instr-" + std::string(d) + ".service"), std::string::npos) << d;
    for (const char* d : {"webconfigd", "zion-setup-code", "zion-ota-agent"}) EXPECT_NE(u.find(std::string(d) + ".service"), std::string::npos) << d;
    for (const char* o : {"factory", "system"}) EXPECT_NE(u.find("ConditionPathExists=|/pst/system/." + std::string(o) + "-reset\n"), std::string::npos) << o;
}
