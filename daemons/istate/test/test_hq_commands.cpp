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
 * @file daemons/istate/test/test_hq_commands.cpp
 * @brief HQ command queue: once per id across restarts, expiry, deferred results.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>

#include "instr/istate/hq_commands.h"

using namespace instr;
using namespace instr::istate;
using zionhq::agent::Command;
using zionhq::agent::CommandAck;

namespace
{

/// @brief Context for handlers that only need finish() and stopping().
struct Context : HqCommandContext
{
    HqCommands* commands = nullptr;
    std::atomic<bool> stop{false};
    Result<JValue> relay(const std::string&, const std::string&, const JValue&, double) override
    {
        return Result<JValue>::fail(Errc::Unavailable, "no spokes here");
    }
    Error download(const DownloadRequest&, const HttpTransfer::Progress&) override
    {
        return Error::make(Errc::Unavailable, "no network here");
    }
    Error upload_backup(const std::string&, const std::string&) override
    {
        return Error::make(Errc::Unavailable, "no network here");
    }
    std::string transfer_dir() const override
    {
        return "/pst/state/istate/transfers";
    }
    void report_update(const zionhq::agent::UpdateProgress&) override
    {
    }
    void finish(const std::string& id, const CommandOutcome& o) override
    {
        commands->finish(id, o);
    }
    bool stopping() const override
    {
        return stop;
    }
};

/// @brief One run of istate over a filesystem that outlives it.
struct Device
{
    explicit Device(IFileSystem& fs) : commands(fs, "/pst/state/istate/hq-commands.json", ctx, [this](const CommandAck& a) { on_ack(a); }, log)
    {
        ctx.commands = &commands;
    }
    ~Device()
    {
        ctx.stop = true;
        commands.stop();
    }
    void on_ack(const CommandAck& a)
    {
        std::lock_guard<std::mutex> lk(mu);
        acks.push_back(a);
        cv.notify_all();
    }
    bool wait_acks(size_t n)
    {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::seconds(5), [&] { return acks.size() >= n; });
    }
    SystemTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    Context ctx;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<CommandAck> acks;
    HqCommands commands;
};

Command backup(const std::string& id, int64_t expires = 0)
{
    Command c;
    c.set_command_id(id);
    c.mutable_take_backup_now();
    c.set_expires_at_unix_ms(expires);
    return c;
}

} // namespace

TEST(HqCommands, RepeatedCommandRunsOnceAcrossRestarts)
{
    SimulatedFileSystem fs;
    std::atomic<int> runs{0};
    auto handler = [&](const Command&, bool, HqCommandContext&) {
        ++runs;
        return CommandOutcome::failure("disk full");
    };
    for (int boot = 0; boot < 2; ++boot)
    {
        Device d(fs);
        d.commands.set_handler(Command::kTakeBackupNow, handler);
        d.commands.start();
        d.commands.receive(backup("a"), 1000);
        ASSERT_TRUE(d.wait_acks(1));
        d.commands.receive(backup("a"), 1000);
        ASSERT_TRUE(d.wait_acks(2));
        for (const auto& a : d.acks)
        {
            EXPECT_EQ(a.command_id(), "a");
            EXPECT_FALSE(a.success());
            EXPECT_EQ(a.error(), "disk full");
        }
    }
    EXPECT_EQ(runs, 1);
}

TEST(HqCommands, ExpiredAndUnknownCommandsAreRefusedWithAnAck)
{
    SimulatedFileSystem fs;
    Device d(fs);
    std::atomic<int> runs{0};
    d.commands.set_handler(Command::kTakeBackupNow, [&](const Command&, bool, HqCommandContext&) {
        ++runs;
        return CommandOutcome::success();
    });
    d.commands.start();
    d.commands.receive(backup("late", 999), 1000);
    Command unknown;
    unknown.set_command_id("odd");
    d.commands.receive(unknown, 1000);
    d.commands.receive(backup("", 0), 1000); // no id: nothing to answer
    d.commands.receive(backup("in time", 1000), 1000);
    ASSERT_TRUE(d.wait_acks(3));
    EXPECT_EQ(d.acks[0].error(), "expired");
    EXPECT_EQ(d.acks[1].error(), "unsupported command");
    EXPECT_TRUE(d.acks[2].success());
    EXPECT_EQ(runs, 1);
}

TEST(HqCommands, UnfinishedCommandIsResumedAfterARestart)
{
    SimulatedFileSystem fs;
    {
        Device d(fs);
        std::atomic<bool> started{false};
        d.commands.set_handler(Command::kApplyUpdate, [&](const Command&, bool resumed, HqCommandContext&) {
            EXPECT_FALSE(resumed);
            started = true;
            return CommandOutcome::later();
        });
        d.commands.start();
        Command c;
        c.set_command_id("u1");
        c.mutable_apply_update()->set_version("2.0.0");
        d.commands.receive(c, 0);
        for (int i = 0; i < 500 && !started; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ASSERT_TRUE(started);
        d.commands.receive(c, 0); // repeated while it is still going
        EXPECT_TRUE(d.acks.empty());
    }
    Device d(fs);
    d.commands.set_handler(Command::kApplyUpdate, [&](const Command& c, bool resumed, HqCommandContext& ctx) {
        EXPECT_TRUE(resumed);
        EXPECT_EQ(c.apply_update().version(), "2.0.0");
        ctx.finish("u1", CommandOutcome::success());
        return CommandOutcome::later();
    });
    d.commands.start();
    ASSERT_TRUE(d.wait_acks(1));
    EXPECT_TRUE(d.acks[0].success());
}

TEST(HqCommands, ShutdownLeavesARunningCommandForTheNextStart)
{
    SimulatedFileSystem fs;
    std::atomic<int> runs{0};
    auto handler = [&](const Command&, bool resumed, HqCommandContext& ctx) {
        ++runs;
        if (resumed) return CommandOutcome::success();
        while (!ctx.stopping()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return CommandOutcome::failure("interrupted");
    };
    {
        Device d(fs);
        d.commands.set_handler(Command::kTakeBackupNow, handler);
        d.commands.start();
        d.commands.receive(backup("b"), 0);
        for (int i = 0; i < 500 && runs == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        d.ctx.stop = true;
        d.commands.stop();
        EXPECT_TRUE(d.acks.empty());
    }
    Device d(fs);
    d.commands.set_handler(Command::kTakeBackupNow, handler);
    d.commands.start();
    ASSERT_TRUE(d.wait_acks(1));
    EXPECT_TRUE(d.acks[0].success());
}

TEST(HqCommands, UnwritableLedgerRefusesTheCommand)
{
    SimulatedFileSystem fs;
    Device d(fs);
    std::atomic<int> runs{0};
    d.commands.set_handler(Command::kTakeBackupNow, [&](const Command&, bool, HqCommandContext&) {
        ++runs;
        return CommandOutcome::success();
    });
    d.commands.start();
    ASSERT_TRUE(fs.write("/x", "1").ok());
    fs.fail_writes_after(1);
    d.commands.receive(backup("c"), 0);
    ASSERT_TRUE(d.wait_acks(1));
    EXPECT_FALSE(d.acks[0].success());
    EXPECT_EQ(runs, 0);
    fs.reset_injections();
    d.commands.receive(backup("c"), 0); // HQ tries again and it works
    ASSERT_TRUE(d.wait_acks(2));
    EXPECT_TRUE(d.acks[1].success());
}
