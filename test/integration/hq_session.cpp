// ============================================================================
//  Arches Instrumentation
//
//  Copyright (C) 2026 SoCcentric
//  Author: Sandesh Ghimire (sandesh@soccentric)
//
//  Licensed under the MIT License; see the LICENSE file in the repository root.
//
//  NO WARRANTY:
//  This software is provided "AS IS", without warranty of any kind, either
//  express or implied, including but not limited to the warranties of
//  merchantability, fitness for a particular purpose, and non-infringement.
//  In no event shall Soccentric be liable for any claim, damages, or other
//  liability arising from the use of this software.
// ============================================================================
/**
 * @file test/integration/hq_session.cpp
 * @brief HqClient reconnect pacing over a real Unix socket (REQ §3.4, §11).
 *
 * A device spends much of its life without HQ. That must cost it nothing: no
 * busy loop, and no log line claiming a session that never existed.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SoCcentric. Licensed under the MIT License.
 */

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include <grpcpp/grpcpp.h>

#include "instr/common/filesystem.h"
#include "instr/common/log.h"
#include "instr/istate/core.h"
#include "instr/istate/hubs.h"
#include "instr/platform/simulated.h"

#include "istate.grpc.pb.h"

using namespace instr;
using namespace instr::istate;

namespace
{

/// @brief HQ stand-in: holds each session open, or drops it at once.
class FakeHq : public HqPeer::Service
{
  public:
    explicit FakeHq(bool drop) : drop_(drop)
    {
    }
    grpc::Status Session(grpc::ServerContext*, grpc::ServerReaderWriter<HqFrame, DeviceFrame>* rw) override
    {
        ++sessions;
        DeviceFrame f;
        while (!drop_ && rw->Read(&f)) {}
        return grpc::Status::OK;
    }
    std::atomic<int> sessions{0};

  private:
    bool drop_;
};

struct HqFixture : ::testing::Test
{
    SimulatedFileSystem fs;
    platform::SimulatedPlatform plat;
    SystemTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::string dir;
    std::string target;
    std::unique_ptr<IstateCore> core;

    void SetUp() override
    {
        char tpl[] = "/tmp/instr-hq-XXXXXX";
        dir = ::mkdtemp(tpl);
        target = "unix:" + dir + "/hq.sock";
        IstateOptions opts;
        opts.pst_root = "/pst";
        opts.run_dir = dir;
        fs.mkdirs("/pst");
        core = std::make_unique<IstateCore>(opts, fs, plat, ts, log);
    }
    void TearDown() override
    {
        ::unlink((dir + "/hq.sock").c_str());
        ::rmdir(dir.c_str());
    }
    std::unique_ptr<grpc::Server> serve(FakeHq& hq)
    {
        grpc::ServerBuilder b;
        b.AddListeningPort(target, grpc::InsecureServerCredentials());
        b.RegisterService(&hq);
        return b.BuildAndStart();
    }
};

template <typename Fn> bool wait_for(Fn f)
{
    for (int i = 0; i < 500 && !f(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return f();
}

} // namespace

/// @brief With no HQ listening, no session is claimed and the client waits between attempts.
TEST_F(HqFixture, AbsentHqIsNeverReportedConnected)
{
    HqClient client(*core, log, target);
    client.start();
    bool claimed = false;
    for (int i = 0; i < 100; ++i)
    {
        claimed = claimed || client.connected();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    client.stop();
    EXPECT_FALSE(claimed);
    EXPECT_EQ(core->hq_session().state(), HqSession::State::Backoff);
}

/// @brief An HQ that accepts and drops at once is redialled at the backoff pace, not in a loop.
TEST_F(HqFixture, FlappingHqIsNotHammered)
{
    FakeHq hq(true);
    auto server = serve(hq);
    ASSERT_NE(server, nullptr);
    HqClient client(*core, log, target);
    client.start();
    EXPECT_TRUE(wait_for([&] { return hq.sessions.load() > 0; }));
    std::this_thread::sleep_for(std::chrono::seconds(1));
    client.stop();
    EXPECT_LE(hq.sessions.load(), 2); // the first delay is 2 s ± 20 %
    server->Shutdown();
}

/// @brief A healthy session stays up, and stop() ends it without waiting for HQ to speak.
TEST_F(HqFixture, HealthySessionHoldsAndStopsPromptly)
{
    FakeHq hq(false);
    auto server = serve(hq);
    ASSERT_NE(server, nullptr);
    HqClient client(*core, log, target);
    client.start();
    EXPECT_TRUE(wait_for([&] { return client.connected() && hq.sessions.load() == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    EXPECT_TRUE(client.connected());
    EXPECT_EQ(hq.sessions.load(), 1);
    const auto t0 = std::chrono::steady_clock::now();
    client.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
    EXPECT_FALSE(client.connected());
    server->Shutdown();
}
