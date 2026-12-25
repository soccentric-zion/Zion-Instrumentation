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
 * @file daemons/istate/src/update_flow.cpp
 * @brief an update ordered by HQ, from download to confirmation, across the reboot (REQ §7.9, §11)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/update_flow.h"

#include <chrono>

#include "instr/common/atomic_file.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{
/// @brief True once nothing more will happen.
bool ended(UpdatePhase p)
{
    return p == UpdatePhase::None || p == UpdatePhase::Confirmed || p == UpdatePhase::Failed || p == UpdatePhase::RolledBack;
}

/// @brief Counts what the spoke has read, for progress.
class CountingSource : public PackageSource
{
  public:
    CountingSource(std::shared_ptr<PackageSource> inner, std::function<void(uint64_t)> on_progress) : inner_(std::move(inner)), on_progress_(std::move(on_progress))
    {
    }
    Error seek(uint64_t offset) override
    {
        at_ = offset;
        return inner_->seek(offset);
    }
    Result<std::string> read(size_t max) override
    {
        auto r = inner_->read(max);
        if (r.ok())
        {
            at_ += r->size();
            on_progress_(at_);
        }
        return r;
    }

  private:
    std::shared_ptr<PackageSource> inner_;        ///< The real source.
    std::function<void(uint64_t)> on_progress_;   ///< Receives the position.
    uint64_t at_ = 0;                             ///< Position.
};
} // namespace

UpdateFlow::UpdateFlow(IFileSystem& fs, TimeSource& ts, Logger& log, UpdateBackend& backend, std::string path, std::function<Error()> reboot) : UpdateFlow(fs, ts, log, backend, std::move(path), std::move(reboot), Timing())
{
}

UpdateFlow::UpdateFlow(IFileSystem& fs, TimeSource& ts, Logger& log, UpdateBackend& backend, std::string path, std::function<Error()> reboot, Timing timing)
    : fs_(fs), ts_(ts), log_(log), backend_(backend), path_(std::move(path)), reboot_(std::move(reboot)), timing_(timing)
{
}

UpdateFlow::~UpdateFlow()
{
    stop();
}

// ---------------- record ----------------

void UpdateFlow::load()
{
    auto text = fs_.read(path_);
    if (!text.ok()) return;
    auto j = json_parse(*text);
    if (!j.ok())
    {
        log_.error("istate", "the update record is unreadable; the update it described is forgotten");
        return;
    }
    Record r;
    r.req.command_id = (*j).get_string("command_id");
    r.req.path = (*j).get_string("path");
    r.req.rollout_id = (*j).get_string("rollout_id");
    r.req.artifact_id = (*j).get_string("artifact_id");
    r.req.version = (*j).get_string("version");
    r.req.sha256 = (*j).get_string("sha256");
    r.req.size_bytes = uint64_t((*j).get_number("size_bytes"));
    r.phase = UpdatePhase(int((*j).get_int("phase")));
    r.package_id = (*j).get_string("package_id");
    r.from_slot = (*j).get_string("from_slot");
    r.from_version = (*j).get_string("from_version");
    r.target_slot = (*j).get_string("target_slot");
    r.boot_id = (*j).get_string("boot_id");
    r.detail = (*j).get_string("detail");
    r.reported = (*j).get_bool("reported");
    std::lock_guard<std::mutex> lk(mu_);
    rec_ = r;
    last_ = {r.req.command_id, r.req.rollout_id, r.req.artifact_id, r.phase, 0, r.detail, r.from_version};
}

void UpdateFlow::save()
{
    std::lock_guard<std::mutex> one(file_mu_);
    const Record rec = record(); // the newest: a write never undoes a later one
    JValue j = JValue::object();
    j.set("command_id", JValue(rec.req.command_id));
    j.set("path", JValue(rec.req.path));
    j.set("rollout_id", JValue(rec.req.rollout_id));
    j.set("artifact_id", JValue(rec.req.artifact_id));
    j.set("version", JValue(rec.req.version));
    j.set("sha256", JValue(rec.req.sha256));
    j.set("size_bytes", JValue(double(rec.req.size_bytes)));
    j.set("phase", JValue(int(rec.phase)));
    j.set("package_id", JValue(rec.package_id));
    j.set("from_slot", JValue(rec.from_slot));
    j.set("from_version", JValue(rec.from_version));
    j.set("target_slot", JValue(rec.target_slot));
    j.set("boot_id", JValue(rec.boot_id));
    j.set("detail", JValue(rec.detail));
    j.set("reported", JValue(rec.reported));
    const size_t slash = path_.find_last_of('/');
    if (slash != std::string::npos) (void)fs_.mkdirs(path_.substr(0, slash));
    Error e = AtomicFile::write(fs_, path_, j.dump());
    if (!e.ok()) log_.error("istate", "cannot save the update record: " + e.str());
}

UpdateFlow::Record UpdateFlow::record() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return rec_;
}

// ---------------- reporting ----------------

void UpdateFlow::report(uint32_t percent, const std::string& detail)
{
    UpdateReport r;
    Sink sink;
    {
        std::lock_guard<std::mutex> lk(mu_);
        r.command_id = rec_.req.command_id;
        r.rollout_id = rec_.req.rollout_id;
        r.artifact_id = rec_.req.artifact_id;
        r.phase = rec_.phase;
        r.percent = percent;
        r.detail = detail;
        r.running_version = running_version_.empty() ? rec_.from_version : running_version_;
        last_ = r;
        sink = sink_;
    }
    const bool stored = sink && sink(r);
    if (!stored || !ended(r.phase)) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (rec_.phase != r.phase || rec_.reported) return;
        rec_.reported = true;
    }
    save();
}

void UpdateFlow::set_sink(Sink sink)
{
    bool again = false;
    std::string detail;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sink_ = std::move(sink);
        again = rec_.phase != UpdatePhase::None && !rec_.reported;
        detail = rec_.detail;
    }
    if (again) report(0, detail);
}

void UpdateFlow::enter(UpdatePhase phase, const std::string& detail)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        rec_.phase = phase;
        rec_.detail = detail;
        rec_.reported = false;
    }
    save();
    report(phase == UpdatePhase::Confirmed ? 100 : 0, detail);
}

void UpdateFlow::fail(const std::string& why)
{
    if (stop_) return; // cut short by istate stopping: continued at the next start
    const Record r = record();
    log_.error("istate", "update " + r.req.version + " failed: " + why);
    if (!r.package_id.empty())
    {
        JValue args = JValue::object();
        args.set("package_id", JValue(r.package_id));
        (void)backend_.command("discard", args);
    }
    drop_file();
    enter(UpdatePhase::Failed, why);
}

void UpdateFlow::drop_file()
{
    const std::string path = record().req.path;
    if (path.empty()) return;
    (void)fs_.remove(path, false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        rec_.req.path.clear();
    }
    save();
}

UpdateReport UpdateFlow::last() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return last_;
}

// ---------------- starting ----------------

UpdateFlow::View UpdateFlow::look()
{
    View v;
    auto s = backend_.status();
    if (!s.ok())
    {
        v.error = s.error.message;
        return v;
    }
    v.available = (*s).get_bool("available");
    v.error = (*s).get_string("error");
    v.phase = (*s).get_string("phase");
    v.detail = (*s).get_string("detail");
    v.percent = uint32_t((*s).get_number("percent"));
    if (const JValue* slots = (*s).find("slots"))
        for (const auto& slot : slots->items())
        {
            if (slot.get_bool("next_boot")) v.next = slot.get_string("name");
            if (!slot.get_bool("running")) continue;
            v.slot = slot.get_string("name");
            v.version = slot.get_string("os_version");
            v.health = slot.get_string("health");
        }
    if (!v.version.empty())
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_version_ = v.version;
    }
    return v;
}

Error UpdateFlow::admit(const UpdateRequest& req, View* seen)
{
    if (req.sha256.size() != 64 || req.sha256.find_first_not_of("0123456789abcdef") != std::string::npos) return Error::make(Errc::InvalidArgument, "the update has no valid sha256", "update");
    if (req.size_bytes == 0) return Error::make(Errc::InvalidArgument, "the update has no size", "update");
    if (active()) return Error::make(Errc::Busy, "another update is in progress", "update");
    const View v = look();
    if (!v.available) return Error::make(Errc::Unavailable, v.error.empty() ? "the OTA agent does not answer" : v.error, "update");
    if (v.slot.empty()) return Error::make(Errc::Unavailable, "the running slot is not known", "update");
    if (v.health == "trial") return Error::make(Errc::Busy, "the running system is on trial: confirm it or roll back first", "update");
    if (v.next != v.slot || v.phase == "awaiting-reboot") return Error::make(Errc::Busy, "an installed update is waiting for a reboot", "update");
    if (v.phase != "idle" && v.phase != "failed" && v.phase != "cancelled") return Error::make(Errc::Busy, "another update is in progress (" + v.phase + ")", "update");
    if (seen) *seen = v;
    return Error::none();
}

Error UpdateFlow::can_start(const UpdateRequest& req)
{
    return admit(req, nullptr);
}

Error UpdateFlow::start(const UpdateRequest& req, std::shared_ptr<PackageSource> source)
{
    std::lock_guard<std::mutex> one(start_mu_);
    if (!source && req.path.empty()) return Error::make(Errc::InvalidArgument, "no package", "update");
    View v;
    Error e = admit(req, &v);
    if (!e.ok()) return e;
    const Record before = record();
    // The same package again, and it is what already runs: nothing to do.
    const bool done = before.phase == UpdatePhase::Confirmed && before.req.sha256 == req.sha256 && before.target_slot == v.slot;
    {
        std::lock_guard<std::mutex> lk(mu_);
        rec_ = Record();
        rec_.req = req;
        rec_.from_slot = v.slot;
        rec_.from_version = v.version;
        rec_.boot_id = ts_.boot_id();
        if (done) rec_.target_slot = v.slot;
    }
    if (done)
    {
        drop_file();
        enter(UpdatePhase::Confirmed, "already installed");
        return Error::none();
    }
    enter(UpdatePhase::Downloading, "");
    launch(std::move(source));
    return Error::none();
}

void UpdateFlow::resume()
{
    std::lock_guard<std::mutex> one(start_mu_);
    load();
    const Record r = record();
    if (ended(r.phase))
    {
        if (r.phase != UpdatePhase::None && !r.reported) report(0, r.detail);
        return;
    }
    launch(nullptr);
}

void UpdateFlow::launch(std::shared_ptr<PackageSource> source)
{
    if (worker_.joinable()) worker_.join(); // the previous one has ended
    if (stop_) return;
    worker_ = std::thread([this, source] { run(source); });
}

void UpdateFlow::stop()
{
    stop_ = true;
    std::lock_guard<std::mutex> one(start_mu_);
    if (worker_.joinable()) worker_.join();
}

bool UpdateFlow::active() const
{
    return !ended(record().phase);
}

bool UpdateFlow::nap(int ms)
{
    for (int left = ms; left > 0 && !stop_; left -= 20) std::this_thread::sleep_for(std::chrono::milliseconds(left < 20 ? left : 20));
    return !stop_;
}

// ---------------- the update ----------------

void UpdateFlow::run(std::shared_ptr<PackageSource> source)
{
    while (!stop_)
    {
        const Record r = record();
        switch (r.phase)
        {
        case UpdatePhase::Downloading:
            if (r.package_id.empty() ? !download(source) : !install()) return;
            break;
        case UpdatePhase::Installing: wait_installed(); break;
        case UpdatePhase::Rebooting: wait_rebooted(); break;
        case UpdatePhase::Trial: observe_trial(); break;
        default: return;
        }
    }
}

bool UpdateFlow::download(std::shared_ptr<PackageSource> source)
{
    const Record r = record();
    if (!source && !r.req.path.empty()) source = std::make_shared<FilePackageSource>(r.req.path);
    if (!source)
    {
        // The download belonged to the previous run of istate. The agent keeps
        // the received part, so ordering the update again continues it.
        fail("the download was interrupted by a restart; order the update again to continue it");
        return false;
    }
    uint32_t told = 0;
    auto counted = std::make_shared<CountingSource>(source, [&](uint64_t at) {
        const uint32_t pct = uint32_t(at * 100 / r.req.size_bytes);
        if (pct < told + 5) return;
        told = pct;
        report(pct > 100 ? 100 : pct, "");
    });
    Result<JValue> up;
    // A file can be sent again: wait for an agent that is restarting, as it is
    // when this runs right after boot. What it already holds is not repeated.
    for (int waited_ms = 0;; waited_ms += timing_.poll_ms)
    {
        const View v = look();
        if (v.available) up = backend_.upload(r.req.artifact_id.empty() ? "update.swu" : r.req.artifact_id + ".swu", r.req.size_bytes, r.req.sha256, counted, [this] { return !stop_.load(); });
        else up = Result<JValue>::fail(Errc::Unavailable, v.error, "update");
        if (up.error.code != Errc::Unavailable || r.req.path.empty() || waited_ms > timing_.agent_patience_ms || !nap(timing_.poll_ms)) break;
    }
    if (stop_) return false; // still on record as downloading
    if (!up.ok())
    {
        fail(up.error.message);
        return false;
    }
    if (!(*up).get_bool("ok"))
    {
        fail((*up).get_string("error"));
        return false;
    }
    const std::string version = (*up).get_string("version");
    {
        std::lock_guard<std::mutex> lk(mu_);
        rec_.package_id = (*up).get_string("package_id");
    }
    save();
    if (!r.req.version.empty() && version != r.req.version)
    {
        fail("the package holds version " + version + ", not " + r.req.version);
        return false;
    }
    drop_file(); // the agent has it now
    return true;
}

bool UpdateFlow::install()
{
    // Unattended: wait for the maintenance window, if one is configured.
    std::string told;
    while (true)
    {
        auto w = backend_.command("window-check", JValue::object());
        if (w.ok() && (*w).get_bool("allowed")) break;
        const std::string why = w.ok() ? (*w).get_string("reason") : w.error.message;
        if (why != told) report(100, why);
        told = why;
        if (!nap(w.ok() ? timing_.window_poll_ms : timing_.poll_ms)) return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        rec_.boot_id = ts_.boot_id();
    }
    // On record before it starts: a power cut from here on is judged by which
    // slot comes up, not by what istate remembers having asked for.
    enter(UpdatePhase::Installing, "");
    JValue args = JValue::object();
    args.set("package_id", JValue(record().package_id));
    args.set("unattended", JValue(true));
    auto r = backend_.command("install", args);
    if (!r.ok())
    {
        fail(r.error.message);
        return false;
    }
    return true;
}

void UpdateFlow::wait_installed()
{
    int silent_ms = 0, idle = 0, nameless = 0;
    uint32_t told = 0;
    while (true)
    {
        const View v = look();
        const Record r = record();
        if (!v.available)
        {
            silent_ms += timing_.poll_ms;
            if (silent_ms > timing_.agent_patience_ms) return fail("the OTA agent stopped answering during the install: " + v.error);
        }
        else if (r.boot_id != ts_.boot_id())
        {
            if (v.slot.empty()) return fail("the running slot is not known after a restart during the install");
            // The device restarted before "installed" was on record.
            if (v.slot == r.from_slot) return fail("the device restarted during the install; the old system keeps running");
            {
                std::lock_guard<std::mutex> lk(mu_);
                rec_.target_slot = v.slot;
                rec_.phase = UpdatePhase::Rebooting;
            }
            return save();
        }
        else if (v.phase == "awaiting-reboot")
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                rec_.target_slot = v.next;
            }
            return enter(UpdatePhase::Rebooting, "");
        }
        else if (v.phase == "failed" || v.phase == "cancelled")
        {
            // The reason follows the phase by a moment.
            if (v.phase == "cancelled") return fail("the install was cancelled");
            if (!v.detail.empty() || ++nameless > 3) return fail(v.detail.empty() ? "the install failed" : v.detail);
        }
        else if (v.phase == "idle")
        {
            if (++idle > 3) return fail("the OTA agent restarted during the install");
        }
        else
        {
            idle = silent_ms = 0;
            if (v.percent >= told + 5)
            {
                told = v.percent;
                report(v.percent, v.phase);
            }
        }
        if (!nap(timing_.poll_ms)) return;
    }
}

void UpdateFlow::wait_rebooted()
{
    int waited_ms = timing_.reboot_retry_ms; // ask at once
    while (record().boot_id == ts_.boot_id())
    {
        if (waited_ms >= timing_.reboot_retry_ms)
        {
            waited_ms = 0;
            log_.info("istate", "rebooting into the installed update");
            auto r = backend_.command("reboot", JValue::object());
            if (!r.ok())
            {
                // The agent forgets a finished install when it restarts; the slot is armed all the same.
                log_.warning("istate", "the OTA agent did not reboot: " + r.error.message);
                Error e = reboot_ ? reboot_() : Error::make(Errc::NotSupported, "no way to reboot", "update");
                if (!e.ok()) report(0, "waiting for a reboot: " + e.message);
            }
        }
        if (!nap(timing_.poll_ms)) return;
        waited_ms += timing_.poll_ms;
    }
    observe_trial();
}

void UpdateFlow::observe_trial()
{
    while (true)
    {
        const View v = look();
        const Record r = record();
        if (v.available && !v.slot.empty())
        {
            if (v.slot != r.target_slot) return enter(UpdatePhase::RolledBack, "slot " + r.target_slot + " did not hold; slot " + v.slot + " is running again");
            if (v.health == "confirmed") return enter(UpdatePhase::Confirmed, "");
            if (r.phase != UpdatePhase::Trial) enter(UpdatePhase::Trial, "");
        }
        if (!nap(record().phase == UpdatePhase::Trial ? timing_.trial_poll_ms : timing_.poll_ms)) return;
    }
}

} // namespace istate
} // namespace instr
