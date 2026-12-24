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
 * @file daemons/backup/src/daemon.cpp
 * @brief backup daemon facade: core state, shared command table construction, and spoke wiring (REQ §7.10).
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/backup/daemon.h"

#include <chrono>

namespace instr
{
/// @brief Backup daemon: encrypted archives, restore and reset (§7.10).
namespace backup
{

// ---------------- BackupCore ----------------

Error BackupCore::apply_config(const ConfigDocument& doc)
{
    Config c;
    c.enabled = doc.get_bool("enabled", true);
    c.schedule_enabled = doc.get_bool("schedule_enabled", false);
    c.schedule_interval_s = double(doc.get_int("schedule_interval_s", 86400));
    const int64_t retain = doc.get_int("retain_archives", 5);
    if (c.schedule_interval_s < 60) return Error::make(Errc::InvalidArgument, "schedule_interval_s must be >= 60", "backup config");
    if (retain < 1 || retain > 1000) return Error::make(Errc::InvalidArgument, "retain_archives must be 1 to 1000", "backup config");
    c.retain_archives = uint32_t(retain);
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = c;
    return Error::none();
}

BackupCore::Config BackupCore::config() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

Error BackupCore::set_schedule(bool enabled, double interval_s)
{
    if (!(interval_s >= 60)) return Error::make(Errc::InvalidArgument, "interval_s must be >= 60", "schedule-set");
    std::lock_guard<std::mutex> lk(mu_);
    cfg_.schedule_enabled = enabled;
    cfg_.schedule_interval_s = interval_s;
    return Error::none();
}

void BackupCore::set_istate(SnapshotFn snapshot, CommitFn commit)
{
    std::lock_guard<std::mutex> lk(mu_);
    snapshot_ = std::move(snapshot);
    commit_ = std::move(commit);
}

void BackupCore::set_event_sink(std::function<void(const std::string&, const std::string&, bool, const std::string&)> f)
{
    std::lock_guard<std::mutex> lk(mu_);
    sink_ = std::move(f);
}

void BackupCore::emit(const std::string& action, const std::string& archive, const Error& e)
{
    decltype(sink_) f;
    {
        std::lock_guard<std::mutex> lk(mu_);
        f = sink_;
    }
    if (f) f(action, archive, e.ok(), e.ok() ? "" : e.message);
}

Result<Snapshot> BackupCore::snapshot()
{
    SnapshotFn f;
    {
        std::lock_guard<std::mutex> lk(mu_);
        f = snapshot_;
    }
    return f ? f() : Result<Snapshot>::fail(Errc::Unavailable, "istate is not connected", "backup");
}

Result<ArchiveInfo> BackupCore::create(const std::string& reason)
{
    std::lock_guard<std::mutex> one(work_mu_);
    auto snap = snapshot();
    auto r = snap.ok() ? engine_.create(*snap, ts_.wall_ns() / 1'000'000'000ll, config().retain_archives) : Result<ArchiveInfo>::fail(snap.error);
    emit(reason, r->name, r.error);
    return r;
}

void BackupCore::run_schedule()
{
    const Config c = config();
    if (!c.enabled || !c.schedule_enabled) return;
    const auto have = engine_.list();
    // By the age of the newest archive, not by uptime: a device that restarts
    // every day still gets its backups. A newest archive from the future means
    // the clock is not set yet; wait for it.
    if (!have.empty() && double(ts_.wall_ns() / 1'000'000'000ll - have.front().created_unix_s) < c.schedule_interval_s) return;
    (void)create("scheduled");
}

Result<OpenArchive> BackupCore::check(const std::string& name, FileSet* current)
{
    auto blob = engine_.read(name);
    if (!blob.ok()) return Result<OpenArchive>::fail(blob.error);
    auto snap = snapshot();
    if (!snap.ok()) return Result<OpenArchive>::fail(snap.error);
    if (current) *current = snap->files;
    return BackupEngine::open(*blob, *snap);
}

Result<size_t> BackupCore::restore(const std::string& blob, const std::string& name)
{
    std::lock_guard<std::mutex> one(work_mu_);
    auto snap = snapshot();
    auto archive = snap.ok() ? BackupEngine::open(blob, *snap) : Result<OpenArchive>::fail(snap.error);
    Error e = archive.error;
    if (e.ok())
    {
        CommitFn f;
        {
            std::lock_guard<std::mutex> lk(mu_);
            f = commit_;
        }
        e = f ? f(*archive) : Error::make(Errc::Unavailable, "istate is not connected", "restore");
    }
    emit(e.ok() ? "restore_commit" : "restore_failed", name, e);
    return e.ok() ? Result<size_t>::good(archive->files.size()) : Result<size_t>::fail(e);
}

// ---------------- command table ----------------

/// @brief Render archive metadata as JSON.
/// @param i Archive to render.
/// @return The archive metadata as JSON.
static JValue info_json(const ArchiveInfo& i)
{
    JValue o = JValue::object();
    o.set("name", JValue(i.name));
    o.set("size_bytes", JValue(double(i.size_bytes)));
    o.set("sha256", JValue(i.sha256));
    o.set("created_unix_s", JValue(double(i.created_unix_s)));
    return o;
}

/// @brief Build the backup ctrl command table.
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_backup_table(BackupCore* core)
{
    const ArgSpec name_arg{"name", true, "archive name"};
    auto name_of = [](const std::string& args) {
        auto a = args_object(args);
        return a.ok() ? (*a).get_string("name") : std::string();
    };
    auto restored = [](const Result<size_t>& r) {
        if (!r.ok()) return CommandResult::from_error(r.error);
        JValue o = JValue::object();
        o.set("restored_files", JValue(double(*r)));
        return CommandResult::good(o);
    };
    CommandTable t;
    t.add({"create", "back up the configuration into an encrypted archive", {}, [core](const std::string&) {
               auto r = core->create("create");
               return r.ok() ? CommandResult::good(info_json(*r)) : CommandResult::from_error(r.error);
           }});
    t.add({"list", "list local archives, newest first", {}, [core](const std::string&) {
               JValue arr = JValue::array();
               for (const auto& i : core->engine().list()) arr.push(info_json(i));
               return CommandResult::good(arr);
           }});
    t.add({"verify", "check an archive completely", {name_arg}, [=](const std::string& args) {
               auto r = core->check(name_of(args));
               if (!r.ok()) return CommandResult::from_error(r.error);
               JValue o = JValue::object();
               o.set("verified", JValue(true));
               o.set("files", JValue(double(r->files.size())));
               o.set("created_unix_s", JValue(double(r->manifest.created_unix_s)));
               o.set("device_serial", JValue(r->manifest.device_serial));
               o.set("schema_version", JValue(r->manifest.schema_version));
               o.set("firmware_version", JValue(r->manifest.firmware_version));
               return CommandResult::good(o);
           }});
    t.add({"preview", "what restoring an archive would change", {name_arg}, [=](const std::string& args) {
               FileSet current;
               auto r = core->check(name_of(args), &current);
               if (!r.ok()) return CommandResult::from_error(r.error);
               JValue arr = JValue::array();
               for (const auto& e : BackupEngine::preview(*r, current))
               {
                   JValue v = JValue::object();
                   v.set("path", JValue(e.path));
                   v.set("action", JValue(e.action));
                   v.set("detail", JValue(e.detail));
                   arr.push(v);
               }
               JValue o = JValue::object();
               o.set("entries", arr);
               return CommandResult::good(o);
           }});
    t.add({"restore", "restore an archive: completely, or not at all", {name_arg}, [=](const std::string& args) {
               const std::string name = name_of(args);
               auto blob = core->engine().read(name);
               return blob.ok() ? restored(core->restore(*blob, name)) : CommandResult::from_error(blob.error);
           }});
    t.add({"export", "an archive as base64", {name_arg}, [=](const std::string& args) {
               auto blob = core->engine().read(name_of(args));
               if (!blob.ok()) return CommandResult::from_error(blob.error);
               JValue o = JValue::object();
               o.set("data", JValue(crypto::base64_encode(*blob)));
               return CommandResult::good(o);
           }});
    t.add({"restore-data", "restore an archive given as base64", {{"data", true, "archive, base64"}}, [=](const std::string& args) {
               auto a = args_object(args);
               auto blob = crypto::base64_decode(a.ok() ? (*a).get_string("data") : "");
               if (!blob.ok() || blob->empty()) return CommandResult::err(Errc::InvalidArgument, "data is not base64");
               return restored(core->restore(*blob, "hq"));
           }});
    t.add({"schedule-get", "show the backup schedule", {}, [core](const std::string&) {
               const auto c = core->config();
               JValue o = JValue::object();
               o.set("enabled", JValue(c.schedule_enabled));
               o.set("interval_s", JValue(c.schedule_interval_s));
               return CommandResult::good(o);
           }});
    t.add({"schedule-set", "set the schedule (runtime; config via istate)", {{"enabled", true, "true|false"}, {"interval_s", true, "seconds"}}, [core](const std::string& args) {
               auto a = args_object(args);
               if (!a.ok()) return CommandResult::from_error(a.error);
               Error e = core->set_schedule((*a).get_bool("enabled"), (*a).get_number("interval_s", 0));
               return e.ok() ? CommandResult::good(std::string("{\"set\":true}")) : CommandResult::from_error(e);
           }});
    return t;
}

/// @brief Wire the channel, config sink and handlers together.
/// @param core Domain core.
/// @param log Logger.
/// @param table Command table.
/// @param hub_target istate gRPC target.
/// @param build_version Build version to advertise.
BackupSpoke::BackupSpoke(BackupCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version) : core_(core), log_(log), table_(table)
{
    using ChannelT = SpokeChannel<backup::BackupHub, backup::BackupSpokeFrame, backup::BackupHubFrame>;
    ChannelT::Options o;
    o.target = hub_target;
    o.daemon = "backup";
    o.build_version = build_version;
    o.capabilities = {"snapshot", "restore-preview", "transactional-restore", "encryption", "export"};
    channel_ = std::make_unique<ChannelT>(std::move(o), *log);
    channel_->set_hub_handler([this](const backup::BackupHubFrame& hf) {
        if (hf.has_command())
        {
            common::Ack ack = dispatch_to_ack(table_, hf.command());
            channel_->send_ack(ack);
        }
    });
    hub_ = backup::BackupHub::NewStub(grpc::CreateChannel(hub_target, grpc::InsecureChannelCredentials()));
    core_->set_istate(
        [this] {
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
            backup::SnapshotReply r;
            const grpc::Status st = hub_->Snapshot(&ctx, backup::SnapshotRequest(), &r);
            if (!st.ok()) return Result<Snapshot>::fail(Errc::Unavailable, "istate gave no snapshot: " + st.error_message(), "backup");
            Snapshot s;
            for (const auto& f : r.files()) s.files[f.name()] = f.data();
            s.key = r.key();
            s.device_serial = r.device_serial();
            s.hardware_revision = r.hardware_revision();
            s.schema_version = r.schema_version();
            s.firmware_version = r.firmware_version();
            s.budget_bytes = r.budget_bytes();
            return Result<Snapshot>::good(std::move(s));
        },
        [this](const OpenArchive& a) {
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(60));
            backup::CommitRestoreRequest q;
            for (const auto& kv : a.files)
            {
                auto* f = q.add_files();
                f->set_name(kv.first);
                f->set_data(kv.second);
            }
            q.set_schema_version(a.manifest.schema_version);
            common::Ack r;
            const grpc::Status st = hub_->CommitRestore(&ctx, q, &r);
            if (!st.ok()) return Error::make(Errc::Unavailable, "istate did not answer: " + st.error_message(), "restore");
            return r.ok() ? Error::none() : Error::make(Errc::InvalidArgument, r.message(), "restore");
        });
    core_->set_event_sink([this](const std::string& action, const std::string& archive, bool ok, const std::string& err) { send_event(action, archive, "{}", ok, err); });
    // Until a schema is installed, deliveries still apply — just unvalidated.
    // A packaging slip must not leave a daemon running unconfigured (R10).
    set_schema(JValue::object());
}

/// @brief Install the schema every config delivery must satisfy.
/// @param schema Schema every config delivery must satisfy.
void BackupSpoke::set_schema(JValue schema)
{
    config_sink_ = std::make_unique<ConfigSink>("backup", std::move(schema), [this](const ConfigDocument& doc) { return core_->apply_config(doc); });
    channel_->set_config_handler([this](const common::ConfigDelivery& delivery) { return config_sink_->deliver(delivery.yaml(), delivery.revision()); });
}

/// @brief Start the transport channel.
void BackupSpoke::start()
{
    channel_->start();
}
/// @brief Stop the transport channel.
void BackupSpoke::stop()
{
    channel_->stop();
}

/// @brief Queue a backup event to istate.
/// @param action Event kind.
/// @param archive Archive name.
/// @param meta Detail.
/// @param ok Outcome.
/// @param err Error text when failed.
void BackupSpoke::send_event(const std::string& action, const std::string& archive, const std::string& meta, bool ok, const std::string& err)
{
    channel_->enqueue([&](backup::BackupSpokeFrame& f) {
        auto* e = f.mutable_event();
        e->set_action(action);
        e->set_archive(archive);
        e->set_meta_json(meta);
        e->set_ok(ok);
        e->set_error(err);
    });
}

} // namespace backup
} // namespace instr