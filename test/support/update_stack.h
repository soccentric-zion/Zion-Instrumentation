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
 * @file test/support/update_stack.h
 * @brief istate and the ota spoke, wired over real sockets to an OTA agent, for update tests
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "fake_ota_agent.h"
#include "slow_fs.h"
#include "instr/istate/hubs.h"
#include "instr/ota/daemon.h"
#include "instr/platform/simulated.h"

namespace instr_test
{

/// @brief istate's gRPC server, the ota spoke, and a client in Configuration's place.
///
/// /pst survives power_cycle(); the boot id changes with it.
struct UpdateStack
{
    TempDir dir;
    std::string agent_target;
    SlowFs fs;                                              ///< As fast as the disk until a test sets delay_ms.
    instr::platform::SimulatedPlatform plat;
    instr::ManualTimeSource ts;
    instr::MemorySink sink;
    instr::Logger log{sink, ts};
    std::string ota_yaml = "enabled: true\n";
    std::mutex mu;                                          ///< Guards reports.
    std::vector<instr::istate::UpdateReport> reports;       ///< What HQ was told, one per phase.
    std::atomic<bool> store_reports{true};                  ///< False: HQ's queue takes nothing.

    std::unique_ptr<instr::istate::IstateCore> core;
    std::vector<std::unique_ptr<grpc::Service>> services;
    std::unique_ptr<instr::istate::HubServer> server;
    std::unique_ptr<instr::ota::AgentClient> agent;
    std::unique_ptr<instr::ota::OtaCore> ota;
    instr::CommandTable table;
    std::unique_ptr<instr::ota::OtaSpoke> spoke;
    std::unique_ptr<instr::istate::ConfigurationApi::Stub> api;

    explicit UpdateStack(std::string target) : agent_target(std::move(target))
    {
        fs.mkdirs(pst());
        ::mkdir((dir.path + "/run").c_str(), 0700);
        start();
    }
    ~UpdateStack()
    {
        halt();
    }
    std::string pst() const
    {
        return dir.path + "/pst";
    }
    void start()
    {
        instr::istate::IstateOptions o;
        o.pst_root = pst();
        o.update_timing = {20, 20, 20, 60000, 5000};
        o.run_dir = dir.path + "/run";
        o.build_version = "test";
        o.liveness_hang_timeout_s = 60;
        std::map<std::string, std::string> defaults{{"istate", "enabled: true\n"}, {"ota", ota_yaml}, {"backup", "enabled: true\n"}};
        core = std::make_unique<instr::istate::IstateCore>(o, fs, plat, ts, log);
        core->set_default_provider([defaults] { return defaults; });
        server = instr::istate::build_hub_server(*core, o.run_dir, &services);
        core->boot(defaults);
        core->ops().set_update_sink([this](const instr::istate::UpdateReport& u) {
            std::lock_guard<std::mutex> lk(mu);
            if (reports.empty() || reports.back().phase != u.phase) reports.push_back(u);
            else reports.back() = u;
            return store_reports.load();
        });
        start_spoke();
        api = instr::istate::ConfigurationApi::NewStub(grpc::CreateCustomChannel("unix:" + o.run_dir + "/configuration.sock", grpc::InsecureChannelCredentials(), own_channel()));
    }
    void start_spoke()
    {
        agent = std::make_unique<instr::ota::AgentClient>(agent_target);
        ota = std::make_unique<instr::ota::OtaCore>(fs, *agent, ts, log, pst() + "/state/ota");
        table = instr::ota::build_ota_table(ota.get());
        spoke = std::make_unique<instr::ota::OtaSpoke>(ota.get(), &log, &table, "unix:" + dir.path + "/run/ota.sock", "test");
        spoke->start();
        wait_until([this] { return spoke->config_revision() > 0; });
    }
    void stop_spoke()
    {
        if (spoke) spoke->stop();
        spoke.reset();
        ota.reset();
        agent.reset();
    }
    /// @brief The phases reported, as digits: "12345" is an update that went well.
    std::string phases()
    {
        std::lock_guard<std::mutex> lk(mu);
        std::string out;
        for (const auto& u : reports) out += char('0' + int(u.phase));
        return out;
    }
    std::string last_detail()
    {
        std::lock_guard<std::mutex> lk(mu);
        return reports.empty() ? "" : reports.back().detail;
    }
    /// @brief Order an update the way HQ's client does: a downloaded file.
    instr::Error order(const std::string& data, const std::string& version, const std::string& command = "c1")
    {
        instr::istate::UpdateRequest q;
        q.command_id = command;
        q.rollout_id = "r1";
        q.artifact_id = "a1";
        q.version = version;
        q.sha256 = instr::crypto::sha256(data).hex();
        q.size_bytes = data.size();
        q.path = download(command);
        (void)fs.write(q.path, data);
        return core->ops().apply_update(q);
    }
    /// @brief The file of one order. A refused order must not touch the file of the running one.
    std::string download(const std::string& command = "c1") const
    {
        return dir.path + "/" + command + ".swu";
    }
    void halt()
    {
        if (core) core->shutdown();
        if (server) server->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(200));
        stop_spoke();
        if (server) server->Wait();
        api.reset();
        server.reset();
        services.clear();
        core.reset();
    }
    /// @brief Everything on the device starts again, in a new boot.
    void power_cycle()
    {
        halt();
        ts.bid += "x";
        start();
    }

    instr::istate::UpdateStatus status()
    {
        grpc::ClientContext c;
        instr::istate::UpdateStatus r;
        const grpc::Status s = api->GetUpdateStatus(&c, instr::istate::UpdateStatusRequest(), &r);
        if (!s.ok()) r.set_error("rpc: " + s.error_message());
        return r;
    }
    instr::common::Ack action(const std::string& name, const std::string& package = "")
    {
        grpc::ClientContext c;
        instr::istate::UpdateActionRequest q;
        q.set_action(name);
        q.set_package_id(package);
        q.set_actor("tester");
        instr::common::Ack r;
        const grpc::Status s = api->UpdateAction(&c, q, &r);
        if (!s.ok()) r.set_message("rpc: " + s.error_message());
        return r;
    }
    /// @brief Upload like the web page does.
    /// @param data The file.
    /// @param stop_after Break the connection after this many bytes; 0 = never.
    /// @param chunk Bytes per message.
    instr::istate::UploadUpdateReply upload(const std::string& data, size_t stop_after = 0, size_t chunk = 64 * 1024)
    {
        grpc::ClientContext c;
        instr::istate::UploadUpdateReply r;
        auto w = api->UploadUpdate(&c, &r);
        instr::istate::UploadUpdateChunk m;
        m.set_filename("os.swu");
        m.set_size_bytes(data.size());
        m.set_sha256(instr::crypto::sha256(data).hex());
        m.set_actor("tester");
        w->Write(m);
        for (size_t at = 0; at < data.size(); at += chunk)
        {
            if (stop_after && at >= stop_after)
            {
                wait_until([this] { return status().percent() > 0; }); // some of it has arrived
                c.TryCancel();
                break;
            }
            instr::istate::UploadUpdateChunk d;
            d.set_data(data.substr(at, chunk));
            if (!w->Write(d)) break;
        }
        w->WritesDone();
        const grpc::Status s = w->Finish();
        if (!s.ok()) r.set_error("rpc: " + s.error_message());
        return r;
    }

    static grpc::ChannelArguments own_channel()
    {
        grpc::ChannelArguments a;
        a.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1); // a restarted server is dialled at once
        return a;
    }
};

/// @brief The real zion-ota-agent on a fake device. $ZION_OTA_AGENT names the binary.
struct RealAgent
{
    TempDir dir;
    std::string script = std::string(REPO_ROOT) + "/test/support/fake_device.py";
    pid_t swupdate = -1, agent = -1;

    static const char* binary()
    {
        return ::getenv("ZION_OTA_AGENT");
    }
    std::string at(const std::string& name) const
    {
        return dir.path + "/" + name;
    }
    std::string target() const
    {
        return "unix:" + at("a.sock");
    }
    static pid_t spawn(const std::vector<std::string>& args)
    {
        const pid_t p = ::fork();
        if (p != 0) return p;
        std::vector<char*> v;
        for (const auto& a : args) v.push_back(const_cast<char*>(a.c_str()));
        v.push_back(nullptr);
        ::execvp(v[0], v.data());
        ::_exit(127);
    }
    static int run(const std::vector<std::string>& args)
    {
        int st = -1;
        ::waitpid(spawn(args), &st, 0);
        return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }
    static void end(pid_t& p)
    {
        if (p > 0)
        {
            ::kill(p, SIGTERM);
            ::waitpid(p, nullptr, 0);
        }
        p = -1;
    }
    RealAgent()
    {
        run({"python3", script, "root", at("root"), "--key", at("key.pem")});
        swupdate = spawn({"python3", script, "swupdate", at("root"), at("ctrl"), at("prog")});
        wait_until([this] { return ::access(at("ctrl").c_str(), F_OK) == 0; });
        start();
    }
    ~RealAgent()
    {
        end(agent);
        end(swupdate);
    }
    void start()
    {
        agent = spawn({binary(), "--socket", at("a.sock"), "--root", at("root"), "--group", "no-such-group", "--no-commands", "--auto-confirm", "--auto-confirm-times", "1,1,1e9", "--swupdate-client", script, "--swupdate-ctrl", at("ctrl"), "--swupdate-progress", at("prog")});
        wait_until([this] { return ::access(at("a.sock").c_str(), F_OK) == 0; });
    }
    /// @brief The device comes up again in a slot.
    void reboot_into(const std::string& slot, const std::string& state, const std::string& version)
    {
        end(agent);
        ::unlink(at("a.sock").c_str());
        run({"python3", script, "root", at("root"), "--slot", slot, "--state", state, "--version", version});
        start();
    }
    /// @brief A signed package.
    /// @brief What zion-healthcheck found: "PASS" or "FAIL".
    void health(const std::string& verdict)
    {
        instr::NativeFileSystem fs;
        fs.mkdirs(at("root/run/zion"));
        (void)fs.write(at("root/run/zion/health"), verdict + "\n");
    }
    std::string package(const std::string& version, size_t size, bool sign = true)
    {
        std::vector<std::string> cmd{"python3", script, "package", at("p.swu"), version, at("key.pem"), "--size", std::to_string(size)};
        if (!sign) cmd.push_back("--unsigned");
        run(cmd);
        instr::NativeFileSystem fs;
        return *fs.read(at("p.swu"));
    }
};

} // namespace instr_test
