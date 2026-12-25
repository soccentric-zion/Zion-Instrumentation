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
 * @file daemons/ota/src/daemon.cpp
 * @brief ota daemon facade: agent client, command table and spoke (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/ota/daemon.h"

#include <chrono>

#include "instr/common/atomic_file.h"
#include "instr/common/crypto.h"

namespace instr
{
/// @brief OTA daemon: client of Zion-OTA-Agent (§7.9, §11).
namespace ota
{

namespace
{
constexpr int kUploadAttempts = 6;   // the agent restarts within seconds

/// @brief True for a string of exactly @p n lowercase hex characters.
bool is_hex(const std::string& s, size_t n)
{
    return s.size() == n && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

/// @brief Wait, but not past a stop.
void pause(const std::atomic<bool>& stop, const std::atomic<bool>& also, int ms)
{
    for (int i = 0; i < ms && !stop && !also; i += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

/// @brief Clears a flag when a scope ends.
struct FlagGuard
{
    std::atomic<bool>& flag;   ///< Flag to clear.
    ~FlagGuard()
    {
        flag = false;
    }
};
} // namespace

// ---------------- OtaCore ----------------

OtaCore::OtaCore(IFileSystem& fs, AgentClient& agent, TimeSource& ts, Logger& log, std::string state_dir) : fs_(fs), agent_(agent), ts_(ts), log_(log), state_path_(state_dir + "/state.json")
{
    auto text = fs_.read(state_path_);
    if (!text.ok()) return;
    auto j = json_parse(*text);
    if (!j.ok()) return; // only a cache of what the agent knows
    saved_.package_id = (*j).get_string("package_id");
    saved_.package_version = (*j).get_string("package_version");
    saved_.slot = (*j).get_string("slot");
    saved_.health = (*j).get_string("health");
    saved_.version = (*j).get_string("version");
}

OtaCore::~OtaCore()
{
    stop();
}

void OtaCore::save()
{
    std::lock_guard<std::mutex> one(file_mu_);
    Saved now; // the newest: a write never undoes a later one
    {
        std::lock_guard<std::mutex> lk(mu_);
        now = saved_;
        unsaved_ = false;
    }
    JValue o = JValue::object();
    o.set("package_id", JValue(now.package_id));
    o.set("package_version", JValue(now.package_version));
    o.set("slot", JValue(now.slot));
    o.set("health", JValue(now.health));
    o.set("version", JValue(now.version));
    Error e = AtomicFile::write(fs_, state_path_, o.dump());
    if (!e.ok()) log_.warning("ota", "cannot save state: " + e.str());
}

Error OtaCore::apply_config(const ConfigDocument& doc)
{
    OtaConfig c;
    c.enabled = doc.get_bool("enabled", true);
    c.min_version = doc.get_string("min_version", "0.0.0");
    for (size_t i = 0;; ++i)
    {
        const std::string b = "maintenance_windows." + std::to_string(i) + ".";
        if (!doc.has(b + "day")) break;
        OtaConfig::Window w;
        w.day = doc.get_string(b + "day", "*");
        w.start = doc.get_string(b + "start");
        w.end = doc.get_string(b + "end");
        for (const auto& t : {w.start, w.end})
        {
            auto parsed = parse_time_of_day(t);
            if (!parsed.ok()) return parsed.error;
        }
        c.windows.push_back(w);
    }
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = c;
    configured_ = true;
    return Error::none();
}

std::string OtaCore::hold_reason() const
{
    std::lock_guard<std::mutex> lk(mu_);
    if (!configured_) return "waiting for the update policy";
    return in_maintenance_window(cfg_.windows, ts_.wall_ns() / 1'000'000'000ll) ? "" : "waiting for the maintenance window";
}

OtaConfig OtaCore::config() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

void OtaCore::set_event_sink(std::function<void(const OtaProgressEvent&)> f)
{
    std::lock_guard<std::mutex> lk(mu_);
    sink_ = std::move(f);
}

void OtaCore::emit(const OtaProgressEvent& ev)
{
    std::function<void(const OtaProgressEvent&)> f;
    {
        std::lock_guard<std::mutex> lk(mu_);
        f = sink_;
    }
    if (f) f(ev);
}

JValue OtaCore::status()
{
    JValue o = JValue::object();
    const AgentStatus st = agent_.status();
    o.set("available", JValue(st.available));
    o.set("error", JValue(st.error));
    JValue slots = JValue::array();
    if (!st.available)
    {
        o.set("slots", slots);
        return o;
    }
    for (const auto& s : st.slots)
    {
        JValue v = JValue::object();
        v.set("name", JValue(s.name));
        v.set("os_version", JValue(s.os_version));
        v.set("health", JValue(s.health));
        v.set("running", JValue(s.running));
        v.set("next_boot", JValue(s.next_boot));
        slots.push(v);
    }
    o.set("slots", slots);

    std::string id, version, seen, failure;
    uint32_t percent = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        id = saved_.package_id;
        version = saved_.package_version;
        seen = phase_;
        percent = percent_;
        failure = failure_;
    }
    // An install this process did not see start (field service through
    // OTA-Desktop, or a restart of this daemon) is followed from here on.
    if (st.phase != "idle" && st.phase != seen) ensure_watching();
    if (!id.empty())
    {
        auto held = agent_.upload_state(id);
        if (held.ok() && !held->complete)
        {
            forget_package(id); // poll() writes it down; an answer does not wait for the disk
            id.clear();
            version.clear();
        }
    }

    std::string phase = st.phase, detail = st.blocked_reason;
    if (uploading_)
    {
        phase = "uploading";
        const uint64_t total = upload_total_;
        percent = total ? uint32_t(upload_done_ * 100 / total) : 0;
    }
    else if (phase == "awaiting-reboot") percent = 100;
    else if (phase == "failed") detail = failure;
    else if (!phase_active(phase)) percent = 0;
    if (detail.empty() && !version.empty() && (phase == "idle" || phase == "cancelled")) detail = "version " + version + " is ready to install";
    o.set("phase", JValue(phase));
    o.set("percent", JValue(double(percent)));
    o.set("package_id", JValue(id));
    o.set("package_version", JValue(version));
    o.set("detail", JValue(detail));
    return o;
}

Result<std::string> OtaCore::transfer(const UploadJob& job, const FetchFn& fetch)
{
    UploadSpec spec;
    spec.filename = job.filename;
    spec.size_bytes = job.size_bytes;
    spec.sha256 = job.sha256;
    if (job.sha256.empty())
    {
        uint8_t raw[16];
        Error e = crypto::random_bytes(raw, sizeof(raw));
        if (!e.ok()) return Result<std::string>::fail(e);
        spec.upload_id = crypto::hex_encode(std::string(reinterpret_cast<const char*>(raw), sizeof(raw)));
    }
    else
        // The same package always gets the same id. That is what lets a second
        // attempt continue the first, also after a restart of either side.
        spec.upload_id = job.sha256.substr(0, 32);

    Error last;
    for (int attempt = 0; attempt < kUploadAttempts; ++attempt)
    {
        if (attempt > 0) pause(stopping_, cancel_upload_, 1000);
        if (stopping_ || cancel_upload_) return Result<std::string>::fail(cancel_upload_ ? Errc::Busy : Errc::Unavailable, "upload cancelled", "upload");
        auto held = agent_.upload_state(spec.upload_id);
        if (!held.ok())
        {
            last = held.error;
            if (last.code == Errc::Unavailable) continue;
            return Result<std::string>::fail(last);
        }
        if (held->complete)
        {
            upload_done_ = job.size_bytes;
            return Result<std::string>::good(spec.upload_id);
        }
        if (held->received > job.size_bytes)
        {
            // Not a part of this package.
            Error e = agent_.discard(spec.upload_id);
            if (!e.ok()) return Result<std::string>::fail(e);
            held->received = 0;
        }
        spec.offset = held->exists ? held->received : 0;
        upload_done_ = spec.offset;
        auto reader = fetch(spec.offset);
        // A source that cannot go back (a browser upload) ends the retries; the
        // reason worth reporting is then the one that broke the last attempt.
        if (!reader.ok()) return Result<std::string>::fail(last.ok() ? reader.error : last);
        auto r = agent_.upload(spec, [&]() {
            auto chunk = (*reader)->next();
            if (chunk.ok()) upload_done_ += chunk->size();
            return chunk;
        });
        if (r.ok()) return r;
        last = r.error;
        if (last.code != Errc::Unavailable) break;
        log_.warning("ota", "upload interrupted: " + last.message);
    }
    if (cancel_upload_) return Result<std::string>::fail(Errc::Busy, "upload cancelled", "upload");
    return Result<std::string>::fail(last);
}

Result<JValue> OtaCore::upload(const UploadJob& job, const FetchFn& fetch)
{
    const OtaConfig cfg = config();
    if (!cfg.enabled) return Result<JValue>::fail(Errc::NotSupported, "updates are disabled in the configuration", "upload");
    if (job.size_bytes == 0) return Result<JValue>::fail(Errc::InvalidArgument, "size_bytes is required", "upload");
    if (!job.sha256.empty() && !is_hex(job.sha256, 64)) return Result<JValue>::fail(Errc::InvalidArgument, "sha256 must be 64 lowercase hex characters", "upload");
    if (uploading_.exchange(true)) return Result<JValue>::fail(Errc::Busy, "another upload is in progress", "upload");
    FlagGuard guard{uploading_};
    cancel_upload_ = false;
    upload_total_ = job.size_bytes;
    upload_done_ = 0;

    auto id = transfer(job, fetch);
    if (!id.ok()) return Result<JValue>::fail(id.error);
    auto found = agent_.inspect(*id);
    if (!found.ok()) return Result<JValue>::fail(found.error);
    std::string why;
    if (!found->signature_valid) why = "signature refused: " + found->signature_detail;
    else if (!found->compatible) why = "not for this device: " + found->compat_detail;
    else if (compare_versions(found->version, cfg.min_version) < 0) why = "version " + found->version + " is below the minimum version " + cfg.min_version;
    {
        std::lock_guard<std::mutex> lk(mu_);
        saved_.package_id = why.empty() ? *id : "";
        saved_.package_version = why.empty() ? found->version : "";
    }
    save();
    if (!why.empty()) (void)agent_.discard(*id); // it can never be installed; free the space

    JValue o = JValue::object();
    o.set("ok", JValue(why.empty()));
    o.set("error", JValue(why));
    o.set("package_id", JValue(why.empty() ? *id : std::string()));
    o.set("version", JValue(found->version));
    o.set("signature_valid", JValue(found->signature_valid));
    o.set("compatible", JValue(found->compatible));
    JValue warnings = JValue::array();
    for (const auto& w : found->warnings) warnings.push(JValue(w));
    o.set("warnings", warnings);
    return Result<JValue>::good(o);
}

Result<JValue> OtaCore::inspect(const std::string& package_id)
{
    auto i = agent_.inspect(package_id);
    if (!i.ok()) return Result<JValue>::fail(i.error);
    JValue o = JValue::object();
    o.set("version", JValue(i->version));
    o.set("signature_valid", JValue(i->signature_valid));
    o.set("signature_detail", JValue(i->signature_detail));
    o.set("compatible", JValue(i->compatible));
    o.set("compat_detail", JValue(i->compat_detail));
    JValue warnings = JValue::array();
    for (const auto& w : i->warnings) warnings.push(JValue(w));
    o.set("warnings", warnings);
    return Result<JValue>::good(o);
}

Result<JValue> OtaCore::install(const std::string& package_id, bool unattended)
{
    const OtaConfig cfg = config();
    if (!cfg.enabled) return Result<JValue>::fail(Errc::NotSupported, "updates are disabled in the configuration", "install");
    if (uploading_) return Result<JValue>::fail(Errc::Busy, "an upload is in progress", "install");
    const std::string hold = unattended ? hold_reason() : "";
    if (!hold.empty()) return Result<JValue>::fail(Errc::Busy, hold, "install");
    auto found = agent_.inspect(package_id);
    if (!found.ok()) return Result<JValue>::fail(found.error);
    if (compare_versions(found->version, cfg.min_version) < 0) return Result<JValue>::fail(Errc::VersionMismatch, "version " + found->version + " is below the minimum version " + cfg.min_version, "install");
    {
        std::lock_guard<std::mutex> lk(mu_);
        phase_.clear();
        percent_ = 0;
        failure_.clear();
        // Also for a package staged by someone else: events name its version.
        saved_.package_id = package_id;
        saved_.package_version = found->version;
    }
    save();
    auto id = agent_.start_install(package_id, "");
    if (!id.ok()) return Result<JValue>::fail(id.error);
    ensure_watching();
    JValue o = JValue::object();
    o.set("install_id", JValue(*id));
    return Result<JValue>::good(o);
}

Error OtaCore::cancel()
{
    if (uploading_)
    {
        cancel_upload_ = true;
        agent_.abort_uploads();
        return Error::none();
    }
    return agent_.cancel();
}

Error OtaCore::discard(const std::string& package_id)
{
    if (uploading_) return Error::make(Errc::Busy, "an upload is in progress", "discard");
    Error e = agent_.discard(package_id);
    if (e.ok() && forget_package(package_id)) save();
    return e;
}

bool OtaCore::forget_package(const std::string& package_id)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (saved_.package_id != package_id) return false;
    saved_.package_id.clear();
    saved_.package_version.clear();
    unsaved_ = true;
    return true;
}

void OtaCore::ensure_watching()
{
    std::lock_guard<std::mutex> lk(watch_mu_);
    if (stopping_ || watching_) return;
    if (watcher_.joinable()) watcher_.join(); // it has finished
    watching_ = true;
    watcher_ = std::thread([this] {
        watch_loop();
        watching_ = false;
    });
}

void OtaCore::watch_loop()
{
    uint64_t seq = 0;
    std::string reported;
    uint32_t reported_pct = 0;
    for (int failures = 0; !stopping_ && failures < 30;)
    {
        bool ended = false;
        Error e = agent_.watch("", seq, [&](const agent_pb::InstallEvent& ev) {
            failures = 0;
            seq = ev.sequence();
            const std::string phase = phase_name(ev.phase());
            std::string from, to;
            {
                std::lock_guard<std::mutex> lk(mu_);
                phase_ = phase;
                percent_ = ev.percent();
                if (phase == "failed") failure_ = ev.error();
                from = saved_.version;
                to = saved_.package_version;
            }
            ended = !phase_active(phase);
            if (phase != reported || ev.percent() >= reported_pct + 10)
            {
                reported = phase;
                reported_pct = ev.percent();
                emit({phase, double(ev.percent()) / 100.0, ev.error().empty() ? ev.step_name() : ev.error(), from, to});
            }
            return !ended && !stopping_;
        });
        if (ended || e.ok() || e.code == Errc::NotFound) return; // finished, or the agent restarted and forgot it
        ++failures;
        pause(stopping_, stopping_, 1000);
    }
}

void OtaCore::poll()
{
    if (unsaved_) save();
    const AgentStatus st = agent_.status();
    const SlotView* run = st.running();
    if (!run) return;
    OtaProgressEvent ev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const bool moved = run->name != saved_.slot, changed = run->health != saved_.health;
        if (!moved && !changed) return;
        // Coming back from a slot that was never confirmed is a rollback.
        if (run->health == "trial") ev.stage = "trial";
        else if (moved && saved_.health == "trial") ev.stage = "rolled_back";
        else if (run->health == "confirmed" && saved_.health == "trial") ev.stage = "confirmed";
        ev.progress = 1;
        ev.message = "slot " + run->name + " is running " + run->os_version;
        ev.from_version = saved_.version;
        ev.to_version = run->os_version;
        saved_.slot = run->name;
        saved_.health = run->health;
        saved_.version = run->os_version;
    }
    save();
    if (!ev.stage.empty()) emit(ev);
}

void OtaCore::stop()
{
    stopping_ = true;
    agent_.shutdown();
    std::lock_guard<std::mutex> lk(watch_mu_);
    if (watcher_.joinable()) watcher_.join();
}

// ---------------- command table ----------------

/// @brief Wrap a JSON result as a command result.
static CommandResult reply(const Result<JValue>& r)
{
    return r.ok() ? CommandResult::good(*r) : CommandResult::from_error(r.error);
}

/// @brief Build the ota ctrl command table.
/// @param core Domain core the table reads from.
/// @return The command table.
CommandTable build_ota_table(OtaCore* core)
{
    const ArgSpec package{"package_id", true, "staged package"};
    auto package_of = [](const std::string& args) {
        auto a = args_object(args);
        std::string id = a.ok() ? (*a).get_string("package_id") : "";
        return is_hex(id, 32) ? id : std::string();
    };
    const CommandResult no_package = CommandResult::err(Errc::InvalidArgument, "package_id is required");
    CommandTable t;
    t.add({"status", "slots, install phase and staged package, as the OTA agent reports them", {}, [core](const std::string&) { return CommandResult::good(core->status()); }});
    t.add({"inspect", "signature, compatibility and version of a staged package", {package}, [=](const std::string& args) {
               const std::string id = package_of(args);
               return id.empty() ? no_package : reply(core->inspect(id));
           }});
    t.add({"install", "install a staged package into the inactive slot", {package, {"unattended", false, "true: only within a maintenance window"}}, [=](const std::string& args) {
               const std::string id = package_of(args);
               if (id.empty()) return no_package;
               auto a = args_object(args);
               return reply(core->install(id, (*a).get_bool("unattended")));
           }});
    t.add({"cancel", "cancel the upload or install in progress", {}, [core](const std::string&) { return CommandResult::from_error(core->cancel()); }});
    t.add({"reboot", "reboot into the slot that was just installed", {}, [core](const std::string&) { return CommandResult::from_error(core->agent().reboot()); }});
    t.add({"confirm", "keep the running slot (refused while the health check fails)", {}, [core](const std::string&) { return CommandResult::from_error(core->agent().confirm()); }});
    t.add({"rollback", "go back to the previous slot", {}, [core](const std::string&) {
               auto r = core->agent().rollback();
               if (!r.ok()) return CommandResult::from_error(r.error);
               JValue o = JValue::object();
               o.set("rebooting", JValue(*r));
               return CommandResult::good(o);
           }});
    t.add({"discard", "delete a staged package", {package}, [=](const std::string& args) {
               const std::string id = package_of(args);
               return id.empty() ? no_package : CommandResult::from_error(core->discard(id));
           }});
    t.add({"window-check", "may an unattended install start now?", {}, [core](const std::string&) {
               JValue o = JValue::object();
               const std::string hold = core->hold_reason();
               o.set("allowed", JValue(hold.empty()));
               o.set("reason", JValue(hold));
               return CommandResult::good(o);
           }});
    return t;
}

// ---------------- TaskQueue ----------------

TaskQueue::TaskQueue()
{
    thread_ = std::thread([this] {
        while (true)
        {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return stopped_ || !tasks_.empty(); });
                if (stopped_) return;
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
    });
}

TaskQueue::~TaskQueue()
{
    stop();
}

void TaskQueue::post(std::function<void()> f)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopped_) return;
        tasks_.push_back(std::move(f));
    }
    cv_.notify_one();
}

void TaskQueue::stop()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        stopped_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

// ---------------- OtaSpoke ----------------

namespace
{
/// @brief Reads the package istate offers over OtaHub.FetchPackage.
class HubReader : public PackageReader
{
  public:
    /// @brief Open the stream; the context outlives the reader.
    HubReader(OtaHub::Stub& hub, grpc::ClientContext& ctx, const PackageRequest& req) : ctx_(ctx), stream_(hub.FetchPackage(&ctx, req))
    {
        first_ = read(); // tells at once whether istate can serve from this offset
    }
    /// @brief Whether the first chunk could be read.
    const Error& opened() const
    {
        return first_.error;
    }
    ~HubReader() override
    {
        if (done_) return;
        ctx_.TryCancel();
        (void)stream_->Finish();
    }
    Result<std::string> next() override
    {
        if (!first_read_) return read();
        first_read_ = false;
        return std::move(first_);
    }

  private:
    /// @brief Read one chunk from the stream.
    Result<std::string> read()
    {
        if (done_) return end_;
        PackageData d;
        if (stream_->Read(&d) && !d.data().empty()) return Result<std::string>::good(std::move(*d.mutable_data()));
        done_ = true;
        const grpc::Status s = stream_->Finish();
        // Never Unavailable: that code means "the agent went away, resume".
        if (!s.ok()) end_ = Result<std::string>::fail(Errc::Io, "package source: " + s.error_message(), "FetchPackage");
        return end_;
    }

    grpc::ClientContext& ctx_;                                  ///< Context of the stream.
    std::unique_ptr<grpc::ClientReader<PackageData>> stream_;   ///< The stream.
    bool done_ = false;                                         ///< Finish() was called.
    Result<std::string> end_;                                   ///< What ended it.
    Result<std::string> first_;                                 ///< Read when the stream was opened.
    bool first_read_ = true;                                    ///< first_ was not handed out yet.
};
} // namespace

/// @brief Wire the channel, config sink and handlers together.
/// @param core Domain core.
/// @param log Logger.
/// @param table Command table.
/// @param hub_target istate gRPC target.
/// @param build_version Build version to advertise.
OtaSpoke::OtaSpoke(OtaCore* core, Logger* log, const CommandTable* table, const std::string& hub_target, const std::string& build_version) : core_(core), log_(log), table_(table)
{
    // A connection of its own: packages must not hold up commands and answers.
    grpc::ChannelArguments own;
    own.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    hub_ = OtaHub::NewStub(grpc::CreateCustomChannel(hub_target, grpc::InsecureChannelCredentials(), own));
    using ChannelT = SpokeChannel<ota::OtaHub, ota::OtaSpokeFrame, ota::OtaHubFrame>;
    ChannelT::Options o;
    o.target = hub_target;
    o.daemon = "ota";
    o.build_version = build_version;
    o.capabilities = {"ota-agent", "upload-resume", "maintenance-windows"};
    channel_ = std::make_unique<ChannelT>(std::move(o), *log);
    uploads_ = std::make_unique<TaskQueue>();
    packages_ = std::make_unique<TaskQueue>();
    commands_ = std::make_unique<TaskQueue>();
    questions_ = std::make_unique<TaskQueue>();
    channel_->set_hub_handler([this](const ota::OtaHubFrame& hf) {
        if (!hf.has_command() || hf.command().op() == "liveness-ping") return; // the channel answers pings
        const common::Command cmd = hf.command();
        const std::string& op = cmd.op();
        if (op == "status") return ask_status(cmd);
        (op == "window-check" ? questions_ : op == "upload" ? uploads_ : op == "install" || op == "inspect" ? packages_ : commands_)->post([this, cmd] { run(cmd); });
    });
    core_->set_event_sink([this](const OtaProgressEvent& ev) { send_event(ev); });
    // Until a schema is installed, deliveries still apply — just unvalidated.
    // A packaging slip must not leave a daemon running unconfigured (R10).
    set_schema(JValue::object());
}

OtaSpoke::~OtaSpoke()
{
    stop();
}

void OtaSpoke::ask_status(const common::Command& cmd)
{
    {
        std::lock_guard<std::mutex> lk(asked_mu_);
        asked_.push_back(cmd.id());
        if (asked_.size() > 1) return; // the task posted for the first one answers them all
    }
    questions_->post([this, cmd] {
        std::vector<uint64_t> ids;
        {
            std::lock_guard<std::mutex> lk(asked_mu_);
            ids.swap(asked_);
        }
        common::Ack ack = dispatch_to_ack(table_, cmd);
        for (const uint64_t id : ids)
        {
            ack.set_id(id);
            channel_->send_ack(ack);
        }
    });
}

void OtaSpoke::run(const common::Command& cmd)
{
    if (cmd.op() != "upload")
    {
        channel_->send_ack(dispatch_to_ack(table_, cmd));
        return;
    }
    const CommandResult r = run_upload(cmd.json_args());
    common::Ack ack;
    ack.set_id(cmd.id());
    ack.set_ok(r.ok);
    ack.set_code(r.error_code);
    ack.set_message(r.error_message);
    ack.set_json_payload(r.json_data);
    channel_->send_ack(ack);
}

CommandResult OtaSpoke::run_upload(const std::string& json_args)
{
    auto a = args_object(json_args);
    if (!a.ok()) return CommandResult::from_error(a.error);
    UploadJob job;
    job.transfer_id = (*a).get_string("transfer_id");
    job.filename = (*a).get_string("filename");
    job.size_bytes = uint64_t((*a).get_number("size_bytes"));
    job.sha256 = (*a).get_string("sha256");

    std::unique_ptr<grpc::ClientContext> ctx;
    auto track = [&](std::unique_ptr<grpc::ClientContext> next) {
        std::lock_guard<std::mutex> lk(fetch_mu_);
        fetch_ctx_ = next.get();
        ctx = std::move(next);
        if (ctx && stopped_) ctx->TryCancel();
    };
    auto r = core_->upload(job, [&](uint64_t offset) {
        track(std::make_unique<grpc::ClientContext>());
        PackageRequest req;
        req.set_transfer_id(job.transfer_id);
        req.set_offset(offset);
        auto reader = std::make_unique<HubReader>(*hub_, *ctx, req);
        if (!reader->opened().ok()) return Result<std::unique_ptr<PackageReader>>::fail(reader->opened());
        return Result<std::unique_ptr<PackageReader>>::good(std::move(reader));
    });
    track(nullptr);
    return reply(r);
}

/// @brief Install the schema every config delivery must satisfy.
/// @param schema Schema every config delivery must satisfy.
void OtaSpoke::set_schema(JValue schema)
{
    config_sink_ = std::make_unique<ConfigSink>("ota", std::move(schema), [this](const ConfigDocument& doc) { return core_->apply_config(doc); });
    channel_->set_config_handler([this](const common::ConfigDelivery& delivery) { return config_sink_->deliver(delivery.yaml(), delivery.revision()); });
}

/// @brief Start the transport channel.
void OtaSpoke::start()
{
    channel_->start();
}
/// @brief Stop the transport channel.
void OtaSpoke::stop()
{
    {
        std::lock_guard<std::mutex> lk(fetch_mu_);
        stopped_ = true;
        if (fetch_ctx_) fetch_ctx_->TryCancel();
    }
    core_->stop();
    uploads_->stop();
    packages_->stop();
    commands_->stop();
    questions_->stop();
    channel_->stop();
}

/// @brief Queue a progress event to istate.
/// @param ev Progress event to queue.
void OtaSpoke::send_event(const OtaProgressEvent& ev)
{
    const Stamp now = make_stamp(core_->clock());
    channel_->enqueue([&](ota::OtaSpokeFrame& f) {
        auto* e = f.mutable_event();
        set_ts(e->mutable_ts(), now);
        e->set_stage(ev.stage);
        e->set_progress(ev.progress);
        e->set_message(ev.message);
        e->set_from_version(ev.from_version);
        e->set_to_version(ev.to_version);
    });
}

} // namespace ota
} // namespace instr
