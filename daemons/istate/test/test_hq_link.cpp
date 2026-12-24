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
 * @file daemons/istate/test/test_hq_link.cpp
 * @brief The HQ link against a real TLS AgentLink server: pairing, delivery, refusals and wrong clocks.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>

#include "instr/istate/hq_link.h"
#include "support/fake_hq.h"

using namespace instr;
using namespace instr::istate;
using instr_test::FakeHq;
using instr_test::TestCa;
namespace agent = zionhq::agent;

namespace
{

/// @brief The real clock, with an offset on the wall time.
class ShiftedClock : public SystemTimeSource
{
  public:
    std::atomic<int64_t> shift_ns{0};
    int64_t wall_ns() override
    {
        return SystemTimeSource::wall_ns() + shift_ns;
    }
};

/// @brief A temporary /pst on a real filesystem.
struct TempDir
{
    std::string path;
    TempDir()
    {
        // In memory where possible: every stored frame is synced to disk.
        std::string t = std::string(::access("/dev/shm", W_OK) == 0 ? "/dev/shm" : "/tmp") + "/zp-hq-link-XXXXXX";
        if (!::mkdtemp(t.data())) throw std::runtime_error("no temporary directory");
        path = t;
    }
    ~TempDir()
    {
        std::filesystem::remove_all(path);
    }
};

/// @brief One run of istate's HQ side.
struct Device
{
    std::string root;
    ShiftedClock ts;
    NativeFileSystem fs;
    MemorySink sink;
    Logger log{sink, ts};
    HqOutbox box;
    std::atomic<int> commands{0};
    std::unique_ptr<HqLink> link;

    explicit Device(const std::string& dir, HqLinkTiming timing = fast(), std::string system_ca = "/nonexistent") : root(dir), box(fs, ts, log, spool(dir))
    {
        EXPECT_TRUE(box.open().ok());
        HqLink::Deps d{fs, ts, log, box, state_file(), identity, {}, {}, std::move(system_ca), 0, timing};
        d.on_command = [this](const agent::Command& c) { commands += c.command_id() == "c1"; };
        link = std::make_unique<HqLink>(std::move(d));
        link->start();
    }
    static agent::DeviceIdentity identity()
    {
        agent::DeviceIdentity id;
        id.set_serial("SN-1");
        id.set_board("kv260");
        return id;
    }
    static HqLinkTiming fast()
    {
        HqLinkTiming t;
        t.pair_timeout_s = 5;
        t.connect_timeout_s = 3;
        t.backoff_base_s = 0.05;
        t.backoff_max_s = 0.2;
        t.rejected_retry_s = 0.3;
        return t;
    }
    static HqSpoolConfig spool(const std::string& dir)
    {
        HqSpoolConfig c;
        c.dir = dir + "/state/istate/hq-spool";
        return c;
    }
    std::string state_file() const
    {
        return root + "/system/istate/hq-link.yaml";
    }
    bool wait_state(const std::string& s, double seconds = 15)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until)
        {
            if (link->status().state == s) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }
    bool wait_empty(double seconds = 15)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (std::chrono::steady_clock::now() < until)
        {
            if (box.spool().pending() == 0) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }
};

class HqLinkTest : public ::testing::Test
{
  protected:
    TestCa ca;
    FakeHq hq{ca.issue()};
    TempDir dir;

    void SetUp() override
    {
        hq.pairing_errors["good"] = "";
        hq.pairing_errors["old"] = "token_expired: This pairing token has expired.";
        hq.pairing_errors["spent"] = "token_used: This pairing token was already used or replaced.";
    }
    void pair(Device& d)
    {
        auto r = d.link->pair(hq.endpoint(), "good", ca.pem());
        ASSERT_TRUE(r.ok) << r.code << ": " << r.error;
        EXPECT_EQ(r.device_id, "device-1");
    }
};

/// @brief A port on which nothing listens.
int closed_port()
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    socklen_t n = sizeof(a);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
    ::close(fd);
    return ntohs(a.sin_port);
}

} // namespace

TEST(HqEndpointTest, Parsing)
{
    EXPECT_EQ(HqEndpoint::parse("hq.example.com")->str(), "hq.example.com:50051");
    EXPECT_EQ(HqEndpoint::parse("10.0.0.5:443")->str(), "10.0.0.5:443");
    EXPECT_EQ(HqEndpoint::parse("[fd00::1]:7000")->str(), "[fd00::1]:7000");
    EXPECT_EQ(HqEndpoint::parse("[fd00::1]")->str(), "[fd00::1]:50051");
    for (const char* bad : {"", ":50051", "https://hq", "hq:", "hq:0", "hq:70000", "hq:12x", "fd00::1", "[fd00::1", "[::1]x", "a b", "hq/path", "unix:/run/x", "-o"}) EXPECT_FALSE(HqEndpoint::parse(bad).ok()) << bad;
}

TEST_F(HqLinkTest, PairsConnectsAndIdentifies)
{
    Device d(dir.path);
    EXPECT_EQ(d.link->status().state, "unpaired");
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    ASSERT_TRUE(hq.wait([&] { return !hq.live.empty() && hq.heartbeats >= 2; }));
    EXPECT_EQ(hq.live[0].identity().serial(), "SN-1");
    EXPECT_GT(d.link->status().last_online_unix_ms, 0);

    struct stat st;
    ASSERT_EQ(::stat(d.state_file().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    ASSERT_EQ(::stat((d.state_file() + ".bak").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    for (const auto& r : d.sink.snapshot()) EXPECT_EQ(r.message.find("credential-1"), std::string::npos) << "credential in the log";
}

TEST_F(HqLinkTest, PairingRefusals)
{
    Device d(dir.path);
    const auto code = [&](const std::string& ep, const std::string& token, const std::string& pem) { return d.link->pair(ep, token, pem).code; };
    EXPECT_EQ(code(hq.endpoint(), "never issued", ca.pem()), "token-invalid");
    EXPECT_EQ(code(hq.endpoint(), "", ca.pem()), "token-invalid");
    EXPECT_EQ(code(hq.endpoint(), "old", ca.pem()), "token-expired");
    EXPECT_EQ(code(hq.endpoint(), "spent", ca.pem()), "token-used");
    EXPECT_EQ(code("127.0.0.1:" + std::to_string(closed_port()), "good", ca.pem()), "unreachable");
    EXPECT_EQ(code("no-such-host.invalid", "good", ca.pem()), "unreachable");
    EXPECT_EQ(code("https://hq", "good", ca.pem()), "unreachable");
    EXPECT_EQ(code(hq.endpoint(), "good", TestCa("Other CA").pem()), "tls");
    EXPECT_EQ(code(hq.endpoint(), "good", "not a certificate"), "tls");
    EXPECT_EQ(code(hq.endpoint(), "good", ""), "tls"); // no system trust store here
    EXPECT_EQ(d.link->status().state, "unpaired");
    EXPECT_FALSE(d.fs.exists(d.state_file()));
    pair(d); // none of the attempts used up the token
    EXPECT_EQ(code(hq.endpoint(), "good", ca.pem()), "already-paired");
}

TEST_F(HqLinkTest, CertificateForAnotherNameIsRefused)
{
    FakeHq other(ca.issue("DNS:elsewhere.example"));
    other.pairing_errors["good"] = "";
    Device d(dir.path);
    EXPECT_EQ(d.link->pair(other.endpoint(), "good", ca.pem()).code, "tls");
    EXPECT_EQ(other.pairing_errors["good"], ""); // the token was not sent
}

TEST_F(HqLinkTest, SystemTrustStoreIsUsedWithoutAPrivateCa)
{
    const std::string file = dir.path + "/ca.crt";
    NativeFileSystem fs;
    ASSERT_TRUE(fs.write(file, ca.pem()).ok());
    Device d(dir.path, Device::fast(), file);
    auto r = d.link->pair(hq.endpoint(), "good", "");
    EXPECT_TRUE(r.ok) << r.error;
    EXPECT_TRUE(d.wait_state("online"));
}

/// @brief Neither the old INSTR_HQ_ variables nor gRPC's own may weaken the link.
TEST_F(HqLinkTest, EnvironmentCannotChangeTrustOrTarget)
{
    const std::string file = dir.path + "/rogue.crt";
    NativeFileSystem fs;
    ASSERT_TRUE(fs.write(file, ca.pem()).ok());
    ::setenv("GRPC_DEFAULT_SSL_ROOTS_FILE_PATH", file.c_str(), 1);
    ::setenv("SSL_CERT_FILE", file.c_str(), 1);
    ::setenv("INSTR_HQ_INSECURE", "1", 1);
    ::setenv("https_proxy", "http://127.0.0.1:1", 1);
    {
        Device d(dir.path);
        EXPECT_EQ(d.link->pair(hq.endpoint(), "good", "").code, "tls");
        EXPECT_EQ(d.link->pair(hq.endpoint(), "good", TestCa("Other").pem()).code, "tls");
        pair(d);
    }
    for (const char* v : {"GRPC_DEFAULT_SSL_ROOTS_FILE_PATH", "SSL_CERT_FILE", "INSTR_HQ_INSECURE", "https_proxy"}) ::unsetenv(v);
}

TEST_F(HqLinkTest, PlaintextServerIsRefused)
{
    grpc::ServerBuilder b;
    int port = 0;
    b.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    FakeHq service(ca.issue());
    service.pairing_errors["good"] = "";
    b.RegisterService(&service);
    auto server = b.BuildAndStart();
    Device d(dir.path);
    EXPECT_EQ(d.link->pair("localhost:" + std::to_string(port), "good", ca.pem()).code, "tls");
    EXPECT_EQ(service.pairing_errors["good"], "");
    server->Shutdown();
}

TEST_F(HqLinkTest, PairingSurvivesARestart)
{
    {
        Device d(dir.path);
        pair(d);
        ASSERT_TRUE(d.wait_state("online"));
        ASSERT_TRUE(d.link->set_config_revision(9007199254740993ull).ok());
    }
    Device d(dir.path);
    EXPECT_GT(d.link->status().last_online_unix_ms, 0);
    EXPECT_TRUE(d.wait_state("online"));
    EXPECT_EQ(d.link->device_id(), "device-1");
    EXPECT_EQ(d.link->config_revision(), 9007199254740993ull);
}

/// @brief The gateway dies again and again, sometimes after storing and before acking.
TEST_F(HqLinkTest, KillsMidStreamLoseAndDuplicateNothing)
{
    Device d(dir.path);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    constexpr int kFrames = 1000;
    std::thread producer([&] {
        for (int i = 0; i < kFrames; ++i) d.box.event("test", "n", std::to_string(i));
    });
    for (int round = 0; round < 6; ++round)
    {
        size_t have;
        {
            std::lock_guard<std::mutex> lk(hq.mu);
            hq.kill_after = 37 + round;
            hq.kill_before_ack = round % 2;
            have = hq.stored.size();
        }
        if (!hq.wait([&] { return hq.kill_after == 0 || hq.stored.size() == size_t(kFrames); })) ADD_FAILURE() << "stuck after " << have;
    }
    producer.join();
    ASSERT_TRUE(d.wait_empty(30)) << d.box.spool().pending();
    std::lock_guard<std::mutex> lk(hq.mu);
    ASSERT_EQ(hq.stored.size(), size_t(kFrames));
    EXPECT_GE(hq.connections, 4);
    EXPECT_GT(hq.repeats, 0); // sent again, and recognised by the number
    int i = 0;
    for (const auto& kv : hq.stored)
    {
        EXPECT_EQ(kv.first.second, uint64_t(i + 1));
        EXPECT_EQ(kv.second.event_batch().events(0).detail_json(), std::to_string(i));
        ++i;
    }
    EXPECT_TRUE(std::is_sorted(hq.order.begin(), hq.order.end()));
}

/// @brief istate is killed with frames stored at HQ but unacknowledged: the same numbers come again.
TEST_F(HqLinkTest, ReplayAfterARestartKeepsTheNumbers)
{
    std::string epoch;
    {
        Device d(dir.path);
        pair(d);
        {
            std::lock_guard<std::mutex> lk(hq.mu);
            hq.withhold_acks = true;
        }
        for (int i = 0; i < 20; ++i) d.box.event("test", "n", std::to_string(i));
        ASSERT_TRUE(hq.wait([&] { return hq.stored.size() == 20; }));
        EXPECT_EQ(d.box.spool().pending(), 20u);
        epoch = d.box.spool().epoch();
    }
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.withhold_acks = false;
    }
    Device d(dir.path);
    d.box.event("test", "n", "20");
    ASSERT_TRUE(d.wait_empty());
    std::lock_guard<std::mutex> lk(hq.mu);
    EXPECT_EQ(hq.stored.size(), 21u);
    EXPECT_EQ(hq.repeats, 20);
    EXPECT_EQ(hq.stored.rbegin()->first.first, epoch);
}

TEST_F(HqLinkTest, FramesMadeWhileHqIsAwayArriveLater)
{
    Device d(dir.path);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    hq.stop();
    ASSERT_TRUE(d.wait_state("offline"));
    d.box.fault("{\"rule\":\"flt_ecc_event\",\"severity\":3,\"raw_line\":\"x\"}", 0);
    EXPECT_FALSE(d.link->status().last_error.empty());
    hq.start();
    ASSERT_TRUE(d.wait_empty());
    EXPECT_EQ(hq.stored.begin()->second.fault_event().code(), "flt_ecc_event");
    EXPECT_EQ(d.link->status().last_error, "");
}

TEST_F(HqLinkTest, RevokedCredentialIsReportedAndRetriedSlowly)
{
    Device d(dir.path);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.credential = "another";
        hq.kill_after = 1;
    }
    d.box.event("test", "n", "1");
    ASSERT_TRUE(d.wait_state("rejected"));
    d.box.event("test", "n", "2");
    EXPECT_EQ(d.box.spool().pending() > 0, true);
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.credential = "credential-1"; // enabled again
    }
    EXPECT_TRUE(d.wait_state("online"));
    EXPECT_TRUE(d.wait_empty());
}

TEST_F(HqLinkTest, SilentHqIsLeftAndTriedAgain)
{
    auto t = Device::fast();
    t.silence_timeout_s = 1;
    Device d(dir.path, t);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.mute = true;
    }
    ASSERT_TRUE(hq.wait([&] { return hq.connections >= 2; }, 20));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.mute = false;
    }
    EXPECT_TRUE(d.wait_state("online"));
}

/// @brief Heartbeats are answered but nothing is stored: the frames must not wait forever on this stream.
TEST_F(HqLinkTest, MissingAcksEndTheStream)
{
    auto t = Device::fast();
    t.silence_timeout_s = 1;
    Device d(dir.path, t);
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.withhold_acks = true;
    }
    pair(d);
    d.box.event("test", "n", "1");
    ASSERT_TRUE(hq.wait([&] { return hq.repeats >= 1; }, 20));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.withhold_acks = false;
    }
    EXPECT_TRUE(d.wait_empty());
}

TEST_F(HqLinkTest, WrongClockIsNamedAndRecoversByItself)
{
    Device d(dir.path);
    d.ts.shift_ns = -d.ts.wall_ns(); // 1970: no clock battery
    EXPECT_EQ(d.link->pair(hq.endpoint(), "good", ca.pem()).code, "clock");
    d.ts.shift_ns = 0;
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    d.ts.shift_ns = -SystemTimeSource().wall_ns();
    hq.stop();
    ASSERT_TRUE(d.wait_state("offline"));
    hq.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(d.link->status().state == "online", false);
    EXPECT_EQ(d.link->status().last_error.rfind("clock: ", 0), 0u) << d.link->status().last_error;
    d.ts.shift_ns = 0;
    EXPECT_TRUE(d.wait_state("online"));
}

TEST_F(HqLinkTest, CertificateNotYetValidIsAClockProblem)
{
    FakeHq future(ca.issue("DNS:localhost", 3));
    future.pairing_errors["good"] = "";
    Device d(dir.path);
    auto r = d.link->pair(future.endpoint(), "good", ca.pem());
    EXPECT_EQ(r.code, "clock") << r.error;
    std::this_thread::sleep_for(std::chrono::seconds(4));
    r = d.link->pair(future.endpoint(), "good", ca.pem());
    EXPECT_TRUE(r.ok) << r.error;
    FakeHq past(ca.issue("DNS:localhost", -7200, -3600));
    Device e(dir.path + "/second");
    EXPECT_EQ(e.link->pair(past.endpoint(), "good", ca.pem()).code, "tls");
}

TEST_F(HqLinkTest, UnpairForgetsEverything)
{
    Device d(dir.path);
    EXPECT_EQ(d.link->unpair().code, Errc::NotFound);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.withhold_acks = true;
        hq.pairing_errors["second"] = "";
    }
    d.box.event("test", "n", "for the first owner");
    ASSERT_TRUE(hq.wait([&] { return hq.stored.size() == 1; }));
    ASSERT_TRUE(d.link->unpair().ok());
    EXPECT_EQ(d.link->status().state, "unpaired");
    EXPECT_EQ(d.box.spool().pending(), 0u);
    for (const auto& e : std::filesystem::directory_iterator(dir.path + "/system/istate")) ADD_FAILURE() << "left behind: " << e.path();
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.stored.clear();
        hq.withhold_acks = false;
    }
    auto r = d.link->pair(hq.endpoint(), "second", ca.pem());
    ASSERT_TRUE(r.ok) << r.error;
    d.box.event("test", "n", "new");
    ASSERT_TRUE(hq.wait([&] { return hq.stored.size() == 1; }));
    EXPECT_EQ(hq.stored.begin()->second.event_batch().events(0).detail_json(), "new");
}

TEST_F(HqLinkTest, CommandsUploadUrlsHealthAndTime)
{
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.time_offset_ms = 3'600'000;
    }
    Device d(dir.path);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    EXPECT_NEAR(double(d.link->now_unix_ms()), double(d.ts.wall_ns() / 1'000'000 + 3'600'000), 5000);
    agent::ServerFrame cmd;
    cmd.mutable_command()->set_command_id("c1");
    hq.send(cmd);
    auto url = d.link->request_upload_url({}, 5, {});
    ASSERT_TRUE(url.ok());
    EXPECT_EQ(*url, "https://storage.example/put");
    d.box.telemetry("{\"health\":{\"score\":91},\"samples\":[]}");
    ASSERT_TRUE(hq.wait([&] { return !hq.live.empty() && hq.live.back().has_health(); }));
    EXPECT_EQ(hq.live.back().health().score(), 91);
    for (int i = 0; i < 500 && d.commands == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(d.commands, 1);
    d.link->stop();
    EXPECT_FALSE(d.link->request_upload_url({}, 0.1, {}).ok());
}

TEST_F(HqLinkTest, FlappingHqIsNotHammered)
{
    HqLinkTiming t; // as on a device
    Device d(dir.path, t);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    {
        std::lock_guard<std::mutex> lk(hq.mu);
        hq.connections = 0;
        hq.drop_when_greeted = true;
    }
    hq.stop();
    hq.start();
    std::this_thread::sleep_for(std::chrono::seconds(8));
    std::lock_guard<std::mutex> lk(hq.mu);
    EXPECT_GE(hq.connections, 1);
    EXPECT_LE(hq.connections, 3); // after 2, 4 and 8 s
}

TEST_F(HqLinkTest, StopsPromptly)
{
    Device d(dir.path);
    pair(d);
    ASSERT_TRUE(d.wait_state("online"));
    const auto t0 = std::chrono::steady_clock::now();
    d.link->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
}
