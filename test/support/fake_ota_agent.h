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
 * @file test/support/fake_ota_agent.h
 * @brief an in-process Zion-OTA-Agent for tests: it stores uploads and plays installs, over a real socket
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <stdlib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "instr/common/crypto.h"
#include "zion/ota/v1/ota.grpc.pb.h"

namespace instr_test
{
namespace agent_pb = ::zion::ota::v1;

/// @brief Wait until a condition holds.
/// @param f Condition.
/// @param ms Longest wait.
/// @return Whether it came to hold.
template <typename F> bool wait_until(F f, int ms = 10000)
{
    for (int i = 0; i < ms / 10; ++i)
    {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return f();
}

/// @brief A private temporary directory, removed at the end.
struct TempDir
{
    std::string path;   ///< The directory.
    TempDir()
    {
        char t[] = "/tmp/instr-XXXXXX";
        path = ::mkdtemp(t);
    }
    ~TempDir()
    {
        (void)::system(("rm -rf '" + path + "'").c_str());
    }
};

/// @brief The agent's side of the contract: what it answers is what the real one answers.
///
/// A package starting with "UNSIGNED" fails its signature check and one starting
/// with "OTHERHW" its hardware check. The version is what follows the first '|'.
class FakeOtaAgent final : public agent_pb::Ota::Service
{
  public:
    /// @brief One upload, partial or whole.
    struct Upload
    {
        std::string data;        ///< Bytes held.
        bool complete = false;   ///< Finished and checked.
    };

    explicit FakeOtaAgent(const std::string& socket) : target_("unix:" + socket)
    {
        start();
    }
    ~FakeOtaAgent() override
    {
        stop();
    }
    void start()
    {
        grpc::ServerBuilder b;
        b.AddListeningPort(target_, grpc::InsecureServerCredentials());
        b.RegisterService(this);
        server_ = b.BuildAndStart();
    }
    void stop()
    {
        stopping = true;
        if (server_) server_->Shutdown(std::chrono::system_clock::now() + std::chrono::milliseconds(100));
        server_.reset();
        stopping = false;
    }
    const std::string& target() const
    {
        return target_;
    }

    std::mutex mu;                               ///< Guards everything below.
    std::map<std::string, Upload> uploads;       ///< By id.
    std::vector<uint64_t> offsets;               ///< resume_offset of each upload call.
    uint64_t break_after = 0;                    ///< The next upload call dies once this much is held.
    std::string slot = "A";                      ///< Running slot.
    std::string next = "A";                      ///< Next slot.
    agent_pb::SlotHealth health = agent_pb::SLOT_HEALTH_CONFIRMED;   ///< Of the running slot.
    std::string version = "1.0.0";               ///< Running version.
    bool has_slot_b = true;                      ///< False: a board without A/B.
    agent_pb::InstallPhase phase = agent_pb::PHASE_IDLE;             ///< Install phase.
    std::vector<agent_pb::InstallEvent> events;  ///< Of the current install.
    std::string fail_install;                    ///< Non-empty: the install ends with this error.
    bool hold_install = false;                   ///< The install stays at 50 %.
    std::string installing_version;              ///< Version going into the other slot.
    bool reboot_broken = false;                  ///< Reboot answers 1019, as when systemd refused the last one.
    int reboots = 0;                             ///< Reboot calls accepted.
    std::atomic<int> discard_ms{0};              ///< How long discarding a package takes.
    std::atomic<bool> stopping{false};           ///< Server is going down.

    /// @brief Come back up the way the bootloader would.
    /// @param into Slot that runs now.
    /// @param h Its health.
    /// @param v Its version.
    void boot(const std::string& into, agent_pb::SlotHealth h, const std::string& v)
    {
        std::lock_guard<std::mutex> lk(mu);
        slot = next = into;
        health = h;
        version = v;
        phase = agent_pb::PHASE_IDLE;
        events.clear();
    }

    grpc::Status GetLayout(grpc::ServerContext*, const agent_pb::GetLayoutRequest*, agent_pb::GetLayoutResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        auto fill = [&](agent_pb::SlotInfo* s, const char* name, const char* dev) {
            const bool run = slot == name;
            s->mutable_partition()->set_device(dev);
            s->set_running(run);
            s->set_next_boot(next == name);
            s->set_health(run ? health : next == name ? agent_pb::SLOT_HEALTH_PENDING_BOOT : agent_pb::SLOT_HEALTH_UNKNOWN);
            if (run) s->set_os_version(version);
        };
        fill(r->mutable_slot_a(), "A", "/dev/sda2");
        if (has_slot_b) fill(r->mutable_slot_b(), "B", "/dev/sda3");
        r->set_install_phase(phase);
        if (health == agent_pb::SLOT_HEALTH_TRIAL) r->set_target_blocked_reason("slot is in trial: confirm or roll back first");
        return grpc::Status::OK;
    }
    grpc::Status UploadPackage(grpc::ServerContext* ctx, grpc::ServerReader<agent_pb::UploadRequest>* in, agent_pb::UploadResponse* r) override
    {
        agent_pb::UploadRequest q;
        if (!in->Read(&q) || !q.has_header()) return refuse(1014, "no header");
        const auto h = q.header();
        uint64_t limit = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            offsets.push_back(h.resume_offset());
            if (uploads[h.upload_id()].data.size() != h.resume_offset()) return refuse(1014, "resume_offset does not match");
            limit = break_after;
            break_after = 0;
        }
        while (in->Read(&q))
        {
            std::lock_guard<std::mutex> lk(mu);
            auto& u = uploads[h.upload_id()];
            u.data += q.chunk().data();
            if (limit && u.data.size() >= limit) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "agent restarting");
        }
        std::lock_guard<std::mutex> lk(mu);
        auto& u = uploads[h.upload_id()];
        if (ctx->IsCancelled() || u.data.size() < h.size_bytes()) return grpc::Status(grpc::StatusCode::CANCELLED, "incomplete");
        if (!h.sha256().empty() && instr::crypto::sha256(u.data).hex() != h.sha256())
        {
            uploads.erase(h.upload_id());
            return refuse(1010, "checksum mismatch");
        }
        u.complete = true;
        r->set_package_id(h.upload_id());
        r->set_received_bytes(u.data.size());
        return grpc::Status::OK;
    }
    grpc::Status GetUploadStatus(grpc::ServerContext*, const agent_pb::UploadStatusRequest* q, agent_pb::UploadStatusResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = uploads.find(q->upload_id());
        if (it == uploads.end()) return grpc::Status::OK;
        r->set_exists(true);
        r->set_received_bytes(it->second.data.size());
        r->set_complete(it->second.complete);
        return grpc::Status::OK;
    }
    grpc::Status InspectPackage(grpc::ServerContext*, const agent_pb::InspectRequest* q, agent_pb::InspectResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = uploads.find(q->package_id());
        if (it == uploads.end() || !it->second.complete) return refuse(1015, "no such package");
        const std::string& d = it->second.data;
        r->set_signature_valid(d.rfind("UNSIGNED", 0) != 0);
        r->set_signature_detail(r->signature_valid() ? "ok" : "no signature");
        r->set_compatible(d.rfind("OTHERHW", 0) != 0);
        r->set_compat_detail(r->compatible() ? "ok" : "built for 9.9");
        r->set_package_version(version_of(d));
        return grpc::Status::OK;
    }
    grpc::Status StartInstall(grpc::ServerContext*, const agent_pb::StartInstallRequest* q, agent_pb::StartInstallResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        auto it = uploads.find(q->package_id());
        if (it == uploads.end()) return refuse(1015, "no such package");
        if (health == agent_pb::SLOT_HEALTH_TRIAL) return refuse(1005, "slot is in trial: confirm or roll back first");
        installing_version = version_of(it->second.data);
        events.clear();
        event(agent_pb::PHASE_VERIFYING, 0);
        event(agent_pb::PHASE_WRITING_ROOTFS, 50);
        if (hold_install) return grpc::Status::OK;
        if (!fail_install.empty()) event(agent_pb::PHASE_FAILED, 50, fail_install);
        else
        {
            event(agent_pb::PHASE_DONE_AWAITING_REBOOT, 100);
            next = slot == "A" ? "B" : "A";
        }
        r->set_install_id("i1");
        return grpc::Status::OK;
    }
    grpc::Status WatchInstall(grpc::ServerContext* ctx, const agent_pb::WatchInstallRequest* q, grpc::ServerWriter<agent_pb::InstallEvent>* w) override
    {
        uint64_t seq = q->from_sequence();
        while (!ctx->IsCancelled() && !stopping)
        {
            std::vector<agent_pb::InstallEvent> out;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (events.empty()) return refuse(1015, "no install");
                for (const auto& e : events)
                    if (e.sequence() > seq) out.push_back(e);
            }
            for (const auto& e : out)
            {
                seq = e.sequence();
                if (!w->Write(e)) return grpc::Status::OK;
                if (e.phase() >= agent_pb::PHASE_DONE_AWAITING_REBOOT) return grpc::Status::OK;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return grpc::Status::OK;
    }
    grpc::Status CancelInstall(grpc::ServerContext*, const agent_pb::CancelInstallRequest*, agent_pb::CancelInstallResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        const bool running = phase >= agent_pb::PHASE_VERIFYING && phase <= agent_pb::PHASE_FINALIZING;
        r->set_cancelled(running);
        if (running) event(agent_pb::PHASE_CANCELLED, 0);
        else r->set_detail("nothing to cancel");
        return grpc::Status::OK;
    }
    grpc::Status Reboot(grpc::ServerContext*, const agent_pb::RebootRequest*, agent_pb::RebootResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        if (reboot_broken) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "[1019] The device could not be restarted.");
        if (phase != agent_pb::PHASE_DONE_AWAITING_REBOOT) return refuse(1011, "nothing installed");
        ++reboots;
        r->set_scheduled(true);
        return grpc::Status::OK;
    }
    grpc::Status ConfirmSlot(grpc::ServerContext*, const agent_pb::ConfirmSlotRequest* q, agent_pb::ConfirmSlotResponse* r) override
    {
        std::lock_guard<std::mutex> lk(mu);
        if (q->force()) return refuse(1013, "the client must never force");
        if ((q->slot() == agent_pb::SLOT_B) != (slot == "B")) return refuse(1012, "not the running slot");
        health = agent_pb::SLOT_HEALTH_CONFIRMED;
        r->set_confirmed(true);
        return grpc::Status::OK;
    }
    grpc::Status Rollback(grpc::ServerContext*, const agent_pb::RollbackRequest*, agent_pb::RollbackResponse* r) override
    {
        r->set_scheduled(true);
        return grpc::Status::OK;
    }
    grpc::Status DiscardPackage(grpc::ServerContext*, const agent_pb::DiscardRequest* q, agent_pb::DiscardResponse*) override
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(discard_ms));
        std::lock_guard<std::mutex> lk(mu);
        return uploads.erase(q->package_id()) ? grpc::Status::OK : refuse(1015, "no such package");
    }

  private:
    static grpc::Status refuse(int code, const std::string& text)
    {
        return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "[" + std::to_string(code) + "] " + text);
    }
    static std::string version_of(const std::string& d)
    {
        const size_t a = d.find('|'), b = d.find('|', a + 1);
        return a == std::string::npos ? "" : d.substr(a + 1, b - a - 1);
    }
    void event(agent_pb::InstallPhase p, uint32_t pct, const std::string& error = "")
    {
        agent_pb::InstallEvent e;
        e.set_sequence(events.size() + 1);
        e.set_phase(p);
        e.set_percent(pct);
        e.set_error(error);
        events.push_back(e);
        phase = p;
    }

    std::string target_;                      ///< Where it listens.
    std::unique_ptr<grpc::Server> server_;    ///< Null while stopped.
};

/// @brief A package the fake agent accepts.
/// @param version Its version.
/// @param size Its size in bytes.
/// @param prefix "SIGNED", "UNSIGNED" or "OTHERHW".
/// @return The bytes.
inline std::string fake_package(const std::string& version, size_t size, const std::string& prefix = "SIGNED")
{
    std::string d = prefix + "|" + version + "|";
    while (d.size() < size) d += char('a' + d.size() / 1000 % 26);
    return d;
}

} // namespace instr_test
