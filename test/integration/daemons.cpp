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
 * @file test/integration/daemons.cpp
 * @brief Starts the ten daemon binaries as processes on the directory layout of tmpfiles.d.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "instr/common/json.h"
#include "instr/ctrl/ctrl.h"

using namespace instr;
namespace stdfs = std::filesystem;

namespace
{

const char* const kDaemons[] = {"istate", "networkd", "monitord", "hardware", "faults", "alarms", "logmanager", "telemetry", "ota", "backup"};

/// @brief True when a child has ended; it stays to be collected.
bool ended(pid_t pid)
{
    siginfo_t si{};
    return ::waitid(P_PID, id_t(pid), &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid != 0;
}

/// @brief A device root in a temporary directory and the processes running on it.
struct Device
{
    std::string root;
    std::map<std::string, pid_t> pids;

    Device()
    {
        char tpl[] = "/tmp/instr-dev-XXXXXX";
        root = ::mkdtemp(tpl);
        // Every directory the shipped file creates, with its mode. Owners need root.
        std::ifstream conf(std::string(REPO_ROOT) + "/system/tmpfiles.d/instrumentation.conf");
        std::string line;
        int made = 0;
        while (std::getline(conf, line))
        {
            std::istringstream in(line);
            std::string type, path, mode;
            in >> type >> path >> mode;
            if (type != "d" && type != "D") continue;
            stdfs::create_directories(root + path);
            ::chmod((root + path).c_str(), mode_t(std::stoul(mode, nullptr, 8)));
            ++made;
        }
        EXPECT_GT(made, 10);
        const std::string repo = REPO_ROOT, share = root + "/usr/share/instrumentation";
        stdfs::create_directories(share + "/catalog");
        stdfs::create_directories(root + "/etc/instrumentation");
        const auto all = stdfs::copy_options::recursive;
        stdfs::copy(repo + "/system/defaults", share + "/defaults", all);
        stdfs::copy(repo + "/schemas", share + "/schemas", all);
        stdfs::copy(repo + "/catalog/alarms.yaml", share + "/catalog/alarms.yaml");
        stdfs::copy(repo + "/catalog/fault-rules.yaml", root + "/etc/instrumentation/fault-rules.yaml");
        for (const char* f : {"devices", "capabilities", "resource-profile"}) stdfs::copy(repo + "/descriptors/" + f + "-zynq-ultrascale.yaml", root + "/etc/instrumentation/" + f + ".yaml");
    }
    ~Device()
    {
        for (const auto& p : pids) ::kill(p.second, SIGKILL);
        for (const auto& p : pids) ::waitpid(p.second, nullptr, 0);
        stdfs::remove_all(root);
    }

    void start(const std::string& d)
    {
        const std::string bin = std::string(DAEMON_DIR) + "/" + d + "/" + d, log = root + "/" + d + ".log";
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            const int fd = ::open(log.c_str(), O_CREAT | O_APPEND | O_WRONLY, 0600);
            ::dup2(fd, 1);
            ::dup2(fd, 2);
            for (const char* v : {"INSTR_APPLY_NETWORK", "INSTR_UNIT_CONTROL", "NOTIFY_SOCKET"}) ::unsetenv(v);
            ::execl(bin.c_str(), bin.c_str(), "--root", root.c_str(), "--platform", "simulated", nullptr);
            ::_exit(127);
        }
        ASSERT_GT(pid, 0);
        pids[d] = pid;
    }
    /// @brief Send a signal and collect the process. -1 when it does not end in ten seconds.
    int stop(const std::string& d, int sig)
    {
        ::kill(pids[d], sig);
        for (int i = 0; i < 100; ++i)
        {
            int st = 0;
            if (::waitpid(pids[d], &st, WNOHANG) == pids[d])
            {
                pids.erase(d);
                return st;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return -1;
    }
    /// @brief Spokes that are not connected and ready, and daemons that have ended.
    std::string problems()
    {
        std::string out;
        for (const auto& p : pids)
            if (ended(p.second)) out += p.first + " ended; ";
        ctrl::CtrlClient c(root + "/run/instrumentation/istate-ctrl.sock");
        if (!c.connect().ok()) return out + "istate does not answer";
        const auto r = c.call("spokes", "{}");
        const auto j = json_parse(r.json_data);
        if (!r.ok || !j.ok()) return out + "no spoke list";
        const JValue* list = j->is_array() ? &*j : j->find("spokes");
        if (!list) return out + "unexpected answer: " + r.json_data;
        size_t ready = 0;
        for (const auto& s : list->items())
        {
            if (s.get_string("state") == "ready") ++ready;
            else out += s.get_string("name") + " is " + s.get_string("state") + "; ";
        }
        return ready == 9 ? out : out + std::to_string(ready) + " of 9 ready";
    }
    bool settle(int seconds)
    {
        for (int i = 0; i < seconds * 5; ++i)
        {
            if (problems().empty()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        return false;
    }
    /// @brief CPU seconds a process has used.
    double cpu(const std::string& d)
    {
        std::ifstream f("/proc/" + std::to_string(pids[d]) + "/stat");
        std::string s((std::istreambuf_iterator<char>(f)), {});
        std::istringstream in(s.substr(s.rfind(')') + 2));
        std::string skip;
        for (int i = 0; i < 11; ++i) in >> skip;
        double user = 0, sys = 0;
        in >> user >> sys;
        return (user + sys) / double(::sysconf(_SC_CLK_TCK));
    }
};

} // namespace

/// @brief On a blank device all nine spokes connect, stay connected and idle, and return after istate is killed.
TEST(Daemons, TenProcessesStartIdleAndRecover)
{
    Device dev;
    for (const char* d : kDaemons) dev.start(d);
    ASSERT_TRUE(dev.settle(60)) << dev.problems();

    std::map<std::string, double> before;
    for (const char* d : kDaemons) before[d] = dev.cpu(d);
    for (int i = 0; i < 10; ++i)
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        ASSERT_EQ(dev.problems(), "");
    }
    for (const char* d : kDaemons) EXPECT_LT(dev.cpu(d) - before[d], 2.0) << d << " is busy without work";

    // Nothing readable for others, whatever the umask of the test.
    for (const auto& e : stdfs::recursive_directory_iterator(dev.root + "/pst"))
    {
        if (e.is_regular_file())
        {
            EXPECT_EQ(unsigned(e.status().permissions()) & 077u, 0u) << e.path();
        }
    }

    ASSERT_TRUE(WIFSIGNALED(dev.stop("istate", SIGKILL)));
    std::this_thread::sleep_for(std::chrono::seconds(2));
    dev.start("istate");
    EXPECT_TRUE(dev.settle(60)) << dev.problems();

    ASSERT_TRUE(WIFSIGNALED(dev.stop("monitord", SIGKILL)));
    dev.start("monitord");
    EXPECT_TRUE(dev.settle(60)) << dev.problems();

    // Everything ends on SIGTERM, istate first with all its spokes attached.
    for (const char* d : kDaemons)
    {
        const int st = dev.stop(d, SIGTERM);
        EXPECT_TRUE(st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0) << d << " status " << st;
    }
}

/// @brief Spokes that start long before istate connect once it is there.
TEST(Daemons, SpokesWaitForALateHub)
{
    Device dev;
    for (const char* d : kDaemons)
        if (std::string(d) != "istate") dev.start(d);
    std::this_thread::sleep_for(std::chrono::seconds(5));
    for (const auto& p : dev.pids) EXPECT_FALSE(ended(p.second)) << p.first << " gave up";
    dev.start("istate");
    EXPECT_TRUE(dev.settle(60)) << dev.problems();
}
