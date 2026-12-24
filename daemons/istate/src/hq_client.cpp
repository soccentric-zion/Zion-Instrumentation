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
 * @file daemons/istate/src/hq_client.cpp
 * @brief Connects the hub core to HQ and carries out HQ's commands.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_client.h"

#include <thread>

#include "instr/common/version_gen.h"
#include "instr/istate/core.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace agent = zionhq::agent;

namespace
{

constexpr uint64_t kMaxBackupBytes = 2 * 1024 * 1024; ///< What the backup daemon accepts.

/// @brief VERSION_ID, or VERSION, of an os-release file.
std::string os_version(const std::string& text)
{
    std::string version, version_id;
    for (size_t at = 0; at < text.size();)
    {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0]) value = value.substr(1, value.size() - 2);
        if (line.compare(0, eq, "VERSION_ID") == 0) version_id = value;
        if (line.compare(0, eq, "VERSION") == 0) version = value;
    }
    return utf8_clean(version_id.empty() ? version : version_id);
}

/// @brief True for a command_id that is safe as a file name.
bool plain_name(const std::string& s)
{
    return !s.empty() && s.size() <= 128 && s[0] != '.' && s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") == std::string::npos;
}

} // namespace

/// @brief Bind the client with default options.
/// @param core Hub core.
HqClient::HqClient(IstateCore& core) : HqClient(core, Options())
{
}

/// @brief Bind the client and register it with the core.
/// @param core Hub core.
/// @param opts Settings.
HqClient::HqClient(IstateCore& core, Options opts) : core_(core), opts_(std::move(opts))
{
    const std::string& pst = core_.options().pst_root;
    commands_ = std::make_unique<HqCommands>(
        core_.filesystem(), pst + "/state/istate/hq-commands.json", *this,
        [this](const agent::CommandAck& a) {
            agent::AgentFrame f;
            *f.mutable_command_ack() = a;
            core_.outbox().report(f);
        },
        core_.log());
    commands_->set_handler(agent::Command::kTakeBackupNow, [this](const agent::Command& c, bool, HqCommandContext&) { return take_backup(c); });
    commands_->set_handler(agent::Command::kRestore, [this](const agent::Command& c, bool, HqCommandContext&) { return restore(c); });
    commands_->set_handler(agent::Command::kApplyUpdate, [this](const agent::Command& c, bool, HqCommandContext&) { return apply_update(c); });
    commands_->set_handler(agent::Command::kFactoryReset, [this](const agent::Command&, bool, HqCommandContext&) { return factory_reset(); });

    HqLink::Deps d{core_.filesystem(), core_.clock(), core_.log(), core_.outbox(), pst + "/system/istate/hq-link.yaml", [this] { return identity(); }, {}, {}, opts_.system_ca_file, 0, opts_.timing};
    d.on_command = [this](const agent::Command& c) { commands_->receive(c, link_->now_unix_ms()); };
    d.on_config_push = [this](const agent::ConfigPush& p) { config_->receive(p); };
    link_ = std::make_unique<HqLink>(std::move(d));
    config_ = std::make_unique<HqConfig>(
        core_,
        [this] {
            const HqLink::Status s = link_->status();
            return HqConfig::Trust{s.device_id, link_->signing_key(), link_->config_revision()};
        },
        [this](uint64_t revision) { return link_->set_config_revision(revision); });
    core_.set_hq(this);
    core_.set_hq_online_fn([this] { return link_->status().state == "online"; });
}

/// @brief Stop and unregister.
HqClient::~HqClient()
{
    stop();
    core_.set_hq(nullptr);
    core_.set_hq_online_fn(nullptr);
    core_.ops().set_update_sink(nullptr);
}

/// @brief Start the link and the command thread.
void HqClient::start()
{
    if (!stopping_.exchange(false)) return;
    // Reports of an update that ran across the reboot are waiting for this.
    core_.ops().set_update_sink([this](const UpdateReport& r) {
        agent::AgentFrame f;
        auto* p = f.mutable_update_progress();
        p->set_rollout_id(r.rollout_id);
        p->set_artifact_id(r.artifact_id);
        p->set_phase(agent::UpdateProgress::Phase(int(r.phase)));
        p->set_percent(r.percent);
        p->set_detail(utf8_clean(r.detail));
        p->set_running_version(utf8_clean(r.running_version));
        return core_.outbox().report(f);
    });
    commands_->start();
    link_->start();
}

/// @brief Stop both.
void HqClient::stop()
{
    stopping_ = true;
    link_->stop();
    commands_->stop();
    core_.outbox().flush();
}

/// @brief Pair with HQ.
/// @param endpoint HQ address.
/// @param token Single-use token.
/// @param ca_pem Private CA, or empty.
/// @param actor Who asked.
/// @return The outcome.
HqLink::PairResult HqClient::pair(const std::string& endpoint, const std::string& token, const std::string& ca_pem, const std::string& actor)
{
    auto r = link_->pair(endpoint, token, ca_pem);
    JValue d = JValue::object();
    d.set("action", JValue(std::string("pair")));
    d.set("endpoint", JValue(utf8_clean(endpoint.substr(0, 256))));
    d.set("ok", JValue(r.ok));
    if (!r.ok) d.set("error_code", JValue(r.code));
    core_.audit().append(actor, "configuration-ui", "hq_pairing", d.dump(), core_.clock());
    core_.audit().persist();
    if (r.ok) core_.timeline().append("audit", actor, d.dump(), core_.clock());
    return r;
}

/// @brief Leave HQ and forget everything about it.
/// @param actor Who asked.
/// @return ok(), NotFound when not paired, or the storage error.
Error HqClient::unpair(const std::string& actor)
{
    Error e = link_->unpair();
    if (e.ok())
    {
        commands_->clear();
        config_->reset();
    }
    JValue d = JValue::object();
    d.set("action", JValue(std::string("unpair")));
    d.set("ok", JValue(e.ok()));
    core_.audit().append(actor, "configuration-ui", "hq_pairing", d.dump(), core_.clock());
    core_.audit().persist();
    return e;
}

/// @brief What HQ learns on every connect.
/// @return The identity.
agent::DeviceIdentity HqClient::identity() const
{
    agent::DeviceIdentity id;
    if (auto j = json_parse(core_.system_info_json()); j.ok())
    {
        id.set_serial(utf8_clean(j->get_string("serial")));
        id.set_board(utf8_clean(j->get_string("board_variant")));
        id.set_hw_revision(utf8_clean(j->get_string("hw_revision")));
        id.set_hostname(utf8_clean(j->get_string("hostname")));
        id.set_boot_id(utf8_clean(j->get_string("boot_id")));
        id.set_boot_count(uint32_t(j->get_number("boot_count")));
    }
    if (auto text = core_.filesystem().read(opts_.os_release); text.ok()) id.set_os_version(os_version(*text));
    id.set_suite_version(INSTR_VERSION);
    return id;
}

// ---------------- what command handlers use ----------------

/// @brief Run a daemon's command.
/// @param daemon Daemon to call.
/// @param op Command name.
/// @param args Arguments.
/// @param timeout_s Longest wait.
/// @return Its answer.
Result<JValue> HqClient::relay(const std::string& daemon, const std::string& op, const JValue& args, double timeout_s)
{
    return core_.call_spoke(daemon, op, args, int(timeout_s), [this] { return !stopping(); });
}

/// @brief Transfer settings with the CA given at pairing.
/// @return The helper.
HttpTransfer HqClient::transfer() const
{
    TransferOptions o = opts_.transfer;
    o.ca_file = opts_.system_ca_file;
    o.ca_pem = link_->ca_pem();
    auto ota = core_.config_service().get("ota");
    if (ota.ok()) o.max_download_bytes_per_s = std::max<int64_t>(0, ota->get_int("bandwidth_limit_bytes_per_s", 0));
    return HttpTransfer(std::move(o));
}

/// @brief Fetch a file named by HQ.
/// @param req What and where to.
/// @param progress Optional progress callback.
/// @return ok() once verified and in place.
Error HqClient::download(const DownloadRequest& req, const HttpTransfer::Progress& progress)
{
    core_.filesystem().mkdirs(transfer_dir());
    return transfer().download(req, [&](uint64_t done, uint64_t total) { return !stopping() && (!progress || progress(done, total)); });
}

/// @brief Send a backup to the address HQ gives for it.
/// @param command_id Command that asked for it.
/// @param path The archive.
/// @return ok() once HQ's storage has it.
Error HqClient::upload_backup(const std::string& command_id, const std::string& path)
{
    auto size = core_.filesystem().file_size(path);
    if (!size.ok()) return size.error;
    agent::LogUploadRequest req;
    req.set_kind(agent::LogUploadRequest::BACKUP);
    req.set_size_bytes_estimate(int64_t(*size));
    req.set_command_id(command_id);
    auto url = link_->request_upload_url(req, opts_.upload_url_timeout_s, [this] { return stopping(); });
    if (!url.ok()) return url.error;
    return transfer().upload(*url, path, [this](uint64_t, uint64_t) { return !stopping(); });
}

/// @brief Private directory for files on their way.
/// @return The path.
std::string HqClient::transfer_dir() const
{
    return core_.options().pst_root + "/state/istate/transfers";
}

/// @brief Store an update report for delivery.
/// @param progress The report.
void HqClient::report_update(const agent::UpdateProgress& progress)
{
    agent::AgentFrame f;
    *f.mutable_update_progress() = progress;
    core_.outbox().report(f);
}

/// @brief Give a command its result.
/// @param command_id The command.
/// @param outcome Its result.
void HqClient::finish(const std::string& command_id, const CommandOutcome& outcome)
{
    commands_->finish(command_id, outcome);
}

// ---------------- HQ's commands ----------------

/// @brief A command resumed after a restart comes before the daemons do.
/// @param daemon The daemon it needs.
/// @return ok() once connected.
Error HqClient::wait_for_daemon(const std::string& daemon) const
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(opts_.daemon_wait_s);
    while (!core_.orchestrator().connected(daemon))
    {
        if (stopping() || std::chrono::steady_clock::now() >= until) return Error::make(Errc::Unavailable, "the " + daemon + " daemon is not connected", "HQ command");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return Error::none();
}

/// @brief Make a backup and upload it.
/// @param cmd The command.
/// @return Its result.
CommandOutcome HqClient::take_backup(const agent::Command& cmd)
{
    if (!plain_name(cmd.command_id())) return CommandOutcome::failure("bad command_id");
    if (const Error e = wait_for_daemon("backup"); !e.ok()) return CommandOutcome::failure(e.message);
    core_.filesystem().mkdirs(transfer_dir());
    const std::string path = transfer_dir() + "/backup-" + cmd.command_id();
    auto made = core_.ops().take_backup(path);
    Error e = made.ok() ? upload_backup(cmd.command_id(), path) : made.error;
    core_.filesystem().remove(path, false);
    return e.ok() ? CommandOutcome::success() : CommandOutcome::failure(e.message);
}

/// @brief Download a backup and restore it.
/// @param cmd The command.
/// @return Its result.
CommandOutcome HqClient::restore(const agent::Command& cmd)
{
    if (!plain_name(cmd.command_id())) return CommandOutcome::failure("bad command_id");
    DownloadRequest req;
    req.url = cmd.restore().backup_download_url();
    req.dest = transfer_dir() + "/restore-" + cmd.command_id();
    req.max_bytes = kMaxBackupBytes; // HQ states neither size nor digest; the archive is authenticated itself
    Error e = download(req, {});
    if (e.ok()) e = wait_for_daemon("backup");
    if (e.ok()) e = core_.ops().restore(req.dest);
    core_.filesystem().remove(req.dest, false);
    if (!stopping()) core_.filesystem().remove(req.dest + ".part", false);
    return e.ok() ? CommandOutcome::success() : CommandOutcome::failure(e.message);
}

/// @brief Download an update and hand it to the update flow, which reports from then on.
/// @param cmd The command.
/// @return Success once the flow has accepted the package.
CommandOutcome HqClient::apply_update(const agent::Command& cmd)
{
    const auto& u = cmd.apply_update();
    if (!plain_name(cmd.command_id())) return CommandOutcome::failure("bad command_id");
    // Resumed after a restart between acceptance and the ack.
    if (core_.ops().last_update().command_id == cmd.command_id()) return CommandOutcome::success();
    if (u.checksum_sha256().empty() || u.size_bytes() == 0) return CommandOutcome::failure("the command lacks the package's size or checksum");
    UpdateRequest req;
    req.command_id = cmd.command_id();
    req.rollout_id = u.rollout_id();
    req.artifact_id = u.artifact_id();
    req.version = u.version();
    req.sha256 = u.checksum_sha256();
    req.size_bytes = u.size_bytes();
    req.path = transfer_dir() + "/update-" + cmd.command_id();
    Error e = wait_for_daemon("ota");
    if (e.ok()) e = core_.ops().can_update(req);
    if (!e.ok()) return CommandOutcome::failure(e.message);
    DownloadRequest get;
    get.url = u.artifact_download_url();
    get.dest = req.path;
    get.size_bytes = req.size_bytes;
    get.sha256 = req.sha256;
    uint32_t told = 0;
    const auto report = [&](uint32_t percent) {
        agent::UpdateProgress p;
        p.set_rollout_id(req.rollout_id);
        p.set_artifact_id(req.artifact_id);
        p.set_phase(agent::UpdateProgress::DOWNLOADING);
        p.set_percent(percent);
        report_update(p);
    };
    report(0);
    e = download(get, [&](uint64_t done, uint64_t total) {
        const uint32_t percent = total ? uint32_t(done * 100 / total) : 0;
        // Reports are kept until HQ has them, so only every tenth percent.
        if (percent >= told + 10 && percent < 100) report(told = percent / 10 * 10);
        return true;
    });
    if (e.ok()) e = wait_for_daemon("ota");
    if (e.ok()) e = core_.ops().apply_update(req);
    if (e.ok()) return CommandOutcome::success();
    if (!stopping())
    {
        core_.filesystem().remove(req.path, false);
        core_.filesystem().remove(req.path + ".part", false);
    }
    return CommandOutcome::failure(e.message);
}

/// @brief Order a factory reset; the restart that carries it out leaves time for the answer.
/// @return Its result.
CommandOutcome HqClient::factory_reset()
{
    Error e = core_.ops().factory_reset("hq");
    return e.ok() ? CommandOutcome::success() : CommandOutcome::failure(e.message);
}

} // namespace istate
} // namespace instr
