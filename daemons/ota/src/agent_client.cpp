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
 * @file daemons/ota/src/agent_client.cpp
 * @brief gRPC client of Zion-OTA-Agent, the only process that runs swupdate (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/ota/agent_client.h"

#include <chrono>
#include <cstdlib>

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{

namespace
{
constexpr int kQuickCallS = 5;     // answers from memory or a small file
constexpr int kPackageCallS = 180; // reads the whole package (signature, hashes)

/// @brief Map an agent refusal to the suite's error model.
///
/// The agent puts a stable code in the message, "[1003] text"; the code is kept
/// so the web page can tell the refusals apart.
/// @param s Status returned by the agent.
/// @param what Call that failed.
/// @return The error.
Error to_error(const grpc::Status& s, const char* what)
{
    if (s.ok()) return Error::none();
    const std::string& m = s.error_message();
    const int code = m.size() > 6 && m[0] == '[' ? std::atoi(m.c_str() + 1) : 0;
    Errc e = Errc::Internal;
    switch (code)
    {
    case 1001: e = Errc::SignatureInvalid; break; // signature
    case 1002: e = Errc::NotSupported; break;     // other hardware
    case 1003: e = Errc::VersionMismatch; break;  // downgrade
    case 1004: e = Errc::BudgetExceeded; break;   // no space
    case 1005:                                    // slot on trial
    case 1006:                                    // target is running
    case 1007:                                    // install in progress
    case 1008:                                    // device changed
    case 1011:                                    // nothing to reboot into
    case 1012:                                    // not the running slot
    case 1013: e = Errc::Busy; break;             // health check failing
    case 1009:                                    // swupdate failed
    case 1016:                                    // refused by the package's own checks
    case 1017:                                    // written, not activated
    case 1019: e = Errc::Io; break;               // the restart failed
    case 1010: e = Errc::Corrupt; break;          // checksum
    case 1014: e = Errc::InvalidArgument; break;  // bad upload
    case 1015: e = Errc::NotFound; break;         // no such package
    case 1018: e = Errc::Unavailable; break;      // swupdate does not answer
    default:
        switch (s.error_code())
        {
        case grpc::StatusCode::UNAVAILABLE:
        case grpc::StatusCode::CANCELLED:
        case grpc::StatusCode::DEADLINE_EXCEEDED: e = Errc::Unavailable; break;
        case grpc::StatusCode::NOT_FOUND: e = Errc::NotFound; break;
        case grpc::StatusCode::UNIMPLEMENTED: e = Errc::NotSupported; break;
        default: break;
        }
    }
    // A message with a code is the agent's own answer, so the agent was reached.
    if (e == Errc::Unavailable && code == 0) return Error::make(e, "OTA agent unreachable: " + m, what);
    return Error::make(e, m, what);
}

/// @brief Slot health as istate's UpdateSlot carries it.
/// @param h Agent health.
/// @return The name.
const char* health_name(agent_pb::SlotHealth h)
{
    switch (h)
    {
    case agent_pb::SLOT_HEALTH_CONFIRMED: return "confirmed";
    case agent_pb::SLOT_HEALTH_TRIAL: return "trial";
    case agent_pb::SLOT_HEALTH_PENDING_BOOT: return "pending-boot";
    case agent_pb::SLOT_HEALTH_FAILED: return "failed";
    default: return "unknown";
    }
}
} // namespace

const char* phase_name(agent_pb::InstallPhase p)
{
    switch (p)
    {
    case agent_pb::PHASE_VERIFYING: return "verifying";
    case agent_pb::PHASE_PREPARING: return "preparing";
    case agent_pb::PHASE_WRITING_ROOTFS: return "writing-rootfs";
    case agent_pb::PHASE_WRITING_BOOT: return "writing-boot";
    case agent_pb::PHASE_FINALIZING: return "finalizing";
    case agent_pb::PHASE_DONE_AWAITING_REBOOT: return "awaiting-reboot";
    case agent_pb::PHASE_FAILED: return "failed";
    case agent_pb::PHASE_CANCELLED: return "cancelled";
    default: return "idle";
    }
}

bool phase_active(const std::string& phase)
{
    return phase == "verifying" || phase == "preparing" || phase == "writing-rootfs" || phase == "writing-boot" || phase == "finalizing";
}

const SlotView* AgentStatus::running() const
{
    for (const auto& s : slots)
        if (s.running) return &s;
    return nullptr;
}

class AgentClient::Call
{
  public:
    Call(AgentClient& c, int deadline_s, bool upload = false) : c_(c)
    {
        if (deadline_s > 0) ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(deadline_s));
        std::lock_guard<std::mutex> lk(c_.mu_);
        c_.calls_.insert(&ctx);
        if (upload) c_.uploads_.insert(&ctx);
        if (c_.stopped_) ctx.TryCancel();
    }
    ~Call()
    {
        std::lock_guard<std::mutex> lk(c_.mu_);
        c_.calls_.erase(&ctx);
        c_.uploads_.erase(&ctx);
    }
    Call(const Call&) = delete;
    Call& operator=(const Call&) = delete;

    grpc::ClientContext ctx;   ///< Context of the call.

  private:
    AgentClient& c_;   ///< Owner of the registry.
};

AgentClient::AgentClient(const std::string& target)
{
    grpc::ChannelArguments args;
    // The agent restarts in a second; the default backoff would hide it for two minutes.
    args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 100);
    args.SetInt(GRPC_ARG_MIN_RECONNECT_BACKOFF_MS, 100);
    args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 1000);
    channel_ = grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), args);
    stub_ = agent_pb::Ota::NewStub(channel_);
    // A connection of its own: a question must not wait behind a package.
    args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    upload_stub_ = agent_pb::Ota::NewStub(grpc::CreateCustomChannel(target, grpc::InsecureChannelCredentials(), args));
}

AgentStatus AgentClient::status()
{
    AgentStatus out;
    Call call(*this, kQuickCallS);
    agent_pb::GetLayoutResponse l;
    Error e = to_error(stub_->GetLayout(&call.ctx, agent_pb::GetLayoutRequest(), &l), "GetLayout");
    if (!e.ok())
    {
        out.error = e.message;
        return out;
    }
    out.available = true;
    out.phase = phase_name(l.install_phase());
    out.blocked_reason = l.target_blocked_reason();
    auto add = [&](const agent_pb::SlotInfo& s, const char* name) {
        // No partition behind it: this board has no such slot, so none is shown.
        if (s.partition().device().empty()) return;
        SlotView v;
        v.name = name;
        v.os_version = s.os_version();
        v.health = health_name(s.health());
        v.running = s.running();
        v.next_boot = s.next_boot();
        out.slots.push_back(v);
    };
    add(l.slot_a(), "A");
    add(l.slot_b(), "B");
    return out;
}

Result<UploadState> AgentClient::upload_state(const std::string& upload_id)
{
    Call call(*this, kQuickCallS);
    agent_pb::UploadStatusRequest req;
    req.set_upload_id(upload_id);
    agent_pb::UploadStatusResponse r;
    Error e = to_error(stub_->GetUploadStatus(&call.ctx, req, &r), "GetUploadStatus");
    if (!e.ok()) return Result<UploadState>::fail(e);
    UploadState s;
    s.exists = r.exists();
    s.complete = r.complete();
    s.received = r.received_bytes();
    return Result<UploadState>::good(s);
}

Result<std::string> AgentClient::upload(const UploadSpec& spec, const NextChunk& next)
{
    Call call(*this, 0, true);
    agent_pb::UploadResponse resp;
    auto w = upload_stub_->UploadPackage(&call.ctx, &resp);
    agent_pb::UploadRequest req;
    auto* h = req.mutable_header();
    h->set_filename(spec.filename);
    h->set_size_bytes(spec.size_bytes);
    h->set_sha256(spec.sha256);
    h->set_upload_id(spec.upload_id);
    h->set_resume_offset(spec.offset);
    bool open = w->Write(req);
    Error source;
    while (open)
    {
        auto chunk = next();
        if (!chunk.ok())
        {
            // The agent keeps an incomplete upload, so the next attempt continues
            // there. Not cancelled: that would drop chunks still on their way.
            source = chunk.error;
            break;
        }
        if (chunk->empty()) break;
        req.mutable_chunk()->set_data(std::move(*chunk));
        open = w->Write(req);
    }
    w->WritesDone();
    const grpc::Status s = w->Finish();
    if (!source.ok()) return Result<std::string>::fail(source);
    if (!s.ok()) return Result<std::string>::fail(to_error(s, "UploadPackage"));
    return Result<std::string>::good(resp.package_id());
}

Result<Inspection> AgentClient::inspect(const std::string& package_id)
{
    Call call(*this, kPackageCallS);
    agent_pb::InspectRequest req;
    req.set_package_id(package_id);
    agent_pb::InspectResponse r;
    Error e = to_error(stub_->InspectPackage(&call.ctx, req, &r), "InspectPackage");
    if (!e.ok()) return Result<Inspection>::fail(e);
    Inspection i;
    i.signature_valid = r.signature_valid();
    i.signature_detail = r.signature_detail();
    i.compatible = r.compatible();
    i.compat_detail = r.compat_detail();
    i.version = r.package_version();
    i.warnings.assign(r.warnings().begin(), r.warnings().end());
    return Result<Inspection>::good(i);
}

Result<std::string> AgentClient::start_install(const std::string& package_id, const std::string& expected_running_version)
{
    Call call(*this, kPackageCallS);
    agent_pb::StartInstallRequest req;
    req.set_package_id(package_id);
    req.set_expected_running_version(expected_running_version);
    agent_pb::StartInstallResponse r;
    Error e = to_error(stub_->StartInstall(&call.ctx, req, &r), "StartInstall");
    return e.ok() ? Result<std::string>::good(r.install_id()) : Result<std::string>::fail(e);
}

Error AgentClient::watch(const std::string& install_id, uint64_t from_sequence, const OnEvent& on_event)
{
    Call call(*this, 0);
    agent_pb::WatchInstallRequest req;
    req.set_install_id(install_id);
    req.set_from_sequence(from_sequence);
    auto r = stub_->WatchInstall(&call.ctx, req);
    agent_pb::InstallEvent ev;
    while (r->Read(&ev))
    {
        if (on_event(ev)) continue;
        call.ctx.TryCancel();
        (void)r->Finish();
        return Error::none();
    }
    return to_error(r->Finish(), "WatchInstall");
}

Error AgentClient::cancel()
{
    Call call(*this, kQuickCallS);
    agent_pb::CancelInstallResponse r;
    Error e = to_error(stub_->CancelInstall(&call.ctx, agent_pb::CancelInstallRequest(), &r), "CancelInstall");
    if (e.ok() && !r.cancelled()) return Error::make(Errc::Busy, r.detail(), "CancelInstall");
    return e;
}

Error AgentClient::reboot()
{
    Call call(*this, kQuickCallS);
    agent_pb::RebootResponse r;
    return to_error(stub_->Reboot(&call.ctx, agent_pb::RebootRequest(), &r), "Reboot");
}

Error AgentClient::confirm()
{
    const AgentStatus st = status();
    if (!st.available) return Error::make(Errc::Unavailable, st.error, "ConfirmSlot");
    const SlotView* run = st.running();
    if (!run) return Error::make(Errc::Busy, "the running slot is not known", "ConfirmSlot");
    Call call(*this, kQuickCallS);
    agent_pb::ConfirmSlotRequest req;
    req.set_slot(run->name == "B" ? agent_pb::SLOT_B : agent_pb::SLOT_A);
    agent_pb::ConfirmSlotResponse r;
    return to_error(stub_->ConfirmSlot(&call.ctx, req, &r), "ConfirmSlot");
}

Result<bool> AgentClient::rollback()
{
    Call call(*this, kQuickCallS);
    agent_pb::RollbackResponse r;
    Error e = to_error(stub_->Rollback(&call.ctx, agent_pb::RollbackRequest(), &r), "Rollback");
    return e.ok() ? Result<bool>::good(r.scheduled()) : Result<bool>::fail(e);
}

Error AgentClient::discard(const std::string& package_id)
{
    Call call(*this, kQuickCallS);
    agent_pb::DiscardRequest req;
    req.set_package_id(package_id);
    agent_pb::DiscardResponse r;
    return to_error(stub_->DiscardPackage(&call.ctx, req, &r), "DiscardPackage");
}

void AgentClient::shutdown()
{
    std::lock_guard<std::mutex> lk(mu_);
    stopped_ = true;
    for (auto* c : calls_) c->TryCancel();
}

void AgentClient::abort_uploads()
{
    std::lock_guard<std::mutex> lk(mu_);
    for (auto* c : uploads_) c->TryCancel();
}

} // namespace ota
} // namespace instr
