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
 * @file daemons/istate/test/test_http_transfer.cpp
 * @brief HTTPS transfers against a real TLS server: resume, checks, limits and refusals.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <signal.h>
#include <sys/stat.h>

#include <chrono>
#include <fstream>
#include <sstream>

#include "instr/common/crypto.h"
#include "instr/istate/http_transfer.h"
#include "support/test_tls.h"

using namespace instr;
using namespace instr::istate;
using namespace instr_test;

namespace
{

struct Transfer : ::testing::Test
{
    TestCa ca;
    HttpsServer server{ca.issue()};
    std::string dir;
    std::string body;

    void SetUp() override
    {
        ::signal(SIGPIPE, SIG_IGN);
        char tpl[] = "/tmp/instr-http-XXXXXX";
        dir = ::mkdtemp(tpl);
        for (int i = 0; body.size() < 300000; ++i) body += std::to_string(i) + ",";
        server.put("/file", body);
    }
    void TearDown() override
    {
        for (const char* f : {"/out", "/out.part", "/in"}) ::unlink((dir + f).c_str());
        ::rmdir(dir.c_str());
    }
    HttpTransfer client(int attempts = 3) const
    {
        TransferOptions o;
        o.ca_pem = ca.pem();
        o.attempts = attempts;
        o.backoff_base_s = 0.01;
        o.backoff_max_s = 0.02;
        return HttpTransfer(o);
    }
    DownloadRequest request() const
    {
        return {server.url("/file"), dir + "/out", body.size(), crypto::sha256(body).hex(), 0};
    }
    static std::string slurp(const std::string& p)
    {
        std::ifstream f(p, std::ios::binary);
        std::ostringstream s;
        s << f.rdbuf();
        return s.str();
    }
    static bool exists(const std::string& p)
    {
        struct stat st;
        return ::stat(p.c_str(), &st) == 0;
    }
};

} // namespace

TEST_F(Transfer, DownloadsPrivatelyAndReportsProgress)
{
    uint64_t last = 0;
    Error e = client().download(request(), [&](uint64_t done, uint64_t total) {
        last = done;
        return total == body.size();
    });
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_EQ(slurp(dir + "/out"), body);
    EXPECT_GT(last, 0u);
    struct stat st;
    ASSERT_EQ(::stat((dir + "/out").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
    EXPECT_FALSE(exists(dir + "/out.part"));
}

/// @brief 300 kB at 100 kB/s: 3 s, less what libcurl lets through before it holds back.
///
/// That is a matter of buffers, not of the rate: usually 70 kB, 180 kB seen once
/// on a busy machine. Without the limit the download takes milliseconds.
TEST_F(Transfer, KeepsToTheSpeedLimit)
{
    TransferOptions o;
    o.ca_pem = ca.pem();
    o.max_download_bytes_per_s = 100000;
    const auto start = std::chrono::steady_clock::now();
    const Error e = HttpTransfer(o).download(request());
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_GT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(900));
}

TEST_F(Transfer, ResumesAfterADroppedConnection)
{
    server.cut_responses = 1;
    Error e = client().download(request());
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_EQ(slurp(dir + "/out"), body);
    auto r = server.ranges();
    ASSERT_EQ(r.size(), 2u);
    EXPECT_EQ(r[1], "bytes=" + std::to_string(body.size() / 2) + "-");
}

TEST_F(Transfer, ResumesInANewProcess)
{
    server.cut_responses = 1;
    EXPECT_FALSE(client(1).download(request()).ok());
    EXPECT_FALSE(exists(dir + "/out"));
    ASSERT_TRUE(client(1).download(request()).ok());
    EXPECT_EQ(slurp(dir + "/out"), body);
    EXPECT_NE(server.ranges().back(), "");
}

TEST_F(Transfer, RestartsWhenTheServerIgnoresRanges)
{
    server.ignore_ranges = true;
    server.cut_responses = 1;
    ASSERT_TRUE(client().download(request()).ok());
    EXPECT_EQ(slurp(dir + "/out"), body);
}

TEST_F(Transfer, StalePartialFileIsReplaced)
{
    std::ofstream(dir + "/out.part") << "left over from another artifact";
    ASSERT_TRUE(client().download(request()).ok());
    EXPECT_EQ(slurp(dir + "/out"), body);
}

TEST_F(Transfer, WrongContentsNeverReachTheDestination)
{
    std::string bad = body;
    bad[1000] ^= 1;
    server.put("/file", bad);
    Error e = client().download(request());
    EXPECT_EQ(e.code, Errc::SignatureInvalid);
    EXPECT_FALSE(exists(dir + "/out"));
    EXPECT_FALSE(exists(dir + "/out.part"));
}

TEST_F(Transfer, SizeIsEnforcedBothWays)
{
    server.put("/file", body + "extra");
    EXPECT_EQ(client().download(request()).code, Errc::InvalidArgument);
    ::unlink((dir + "/out.part").c_str());
    server.put("/file", body.substr(1));
    EXPECT_FALSE(client().download(request()).ok());
    EXPECT_FALSE(exists(dir + "/out"));

    server.put("/file", body);
    DownloadRequest r = request();
    r.size_bytes = 0;
    r.sha256.clear();
    EXPECT_EQ(client().download(r).code, Errc::InvalidArgument); // no bound at all
    r.max_bytes = 1000;
    EXPECT_EQ(client().download(r).code, Errc::InvalidArgument);
    r.max_bytes = body.size();
    EXPECT_TRUE(client().download(r).ok());
}

TEST_F(Transfer, RefusesPlainHttpUntrustedAndMismatchedServers)
{
    DownloadRequest r = request();
    r.url = "http://127.0.0.1:" + std::to_string(server.port()) + "/file";
    EXPECT_EQ(client().download(r).code, Errc::InvalidArgument);
    r.url = "file:///etc/passwd";
    EXPECT_EQ(client().download(r).code, Errc::InvalidArgument);

    TransferOptions o; // system trust only
    o.attempts = 5;
    EXPECT_FALSE(HttpTransfer(o).download(request()).ok());
    HttpsServer other(ca.issue("DNS:elsewhere.example"));
    r.url = other.url("/file");
    EXPECT_FALSE(client().download(r).ok());
    EXPECT_EQ(server.requests + other.requests, 0);
}

TEST_F(Transfer, RetriesBusyServersButNotMissingFiles)
{
    server.fail_requests = 2;
    EXPECT_TRUE(client().download(request()).ok());
    const int before = server.requests;
    DownloadRequest r = request();
    r.url = server.url("/missing?X-Amz-Signature=SECRET");
    Error e = client().download(r);
    EXPECT_EQ(e.code, Errc::NotFound);
    EXPECT_EQ(server.requests, before + 1);
    EXPECT_EQ(e.str().find("SECRET"), std::string::npos);
}

TEST_F(Transfer, CanBeCancelled)
{
    EXPECT_EQ(client().download(request(), [](uint64_t, uint64_t) { return false; }).code, Errc::Busy);
}

TEST_F(Transfer, UploadsAndStartsAgainAfterADrop)
{
    std::ofstream(dir + "/in", std::ios::binary) << body;
    server.cut_responses = 1;
    server.fail_requests = 1;
    Error e = client().upload(server.url("/put?sig=x"), dir + "/in");
    ASSERT_TRUE(e.ok()) << e.str();
    EXPECT_EQ(server.get("/put?sig=x"), body);
    EXPECT_EQ(server.requests, 3);
    EXPECT_FALSE(client().upload("http://127.0.0.1/put", dir + "/in").ok());
}
