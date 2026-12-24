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
 * @file daemons/istate/src/device_ops.cpp
 * @brief what HQ may have done to this device: update, backup, restore, factory reset (REQ §7.9, §7.10, §6.1)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/device_ops.h"

#include <set>

#include "instr/common/atomic_file.h"
#include "instr/common/crypto.h"
#include "instr/istate/core.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

DeviceOps::DeviceOps(IstateCore& core)
    : core_(core), flow_(core.filesystem(), core.clock(), core.log(), core.updates(), core.options().pst_root + "/state/istate/update.json", [&core] { return core.platform().unit_start("reboot.target"); }, core.options().update_timing)
{
}

void DeviceOps::start()
{
    flow_.resume();
}

void DeviceOps::begin_stop()
{
    flow_.begin_stop();
}

void DeviceOps::stop()
{
    flow_.stop();
}

Error DeviceOps::can_update(const UpdateRequest& req)
{
    return flow_.can_start(req);
}

Error DeviceOps::apply_update(const UpdateRequest& req, std::shared_ptr<PackageSource> source)
{
    Error e = flow_.start(req, std::move(source));
    JValue detail = JValue::object();
    detail.set("action", JValue(std::string("apply")));
    detail.set("rollout_id", JValue(req.rollout_id));
    detail.set("version", JValue(req.version));
    detail.set("ok", JValue(e.ok()));
    if (!e.ok()) detail.set("error", JValue(e.message));
    core_.audit().append("hq", "hq", "update", detail.dump(), core_.clock());
    core_.audit().persist();
    core_.timeline().append("update", "hq", detail.dump(), core_.clock());
    return e;
}

void DeviceOps::set_update_sink(UpdateFlow::Sink sink)
{
    flow_.set_sink(std::move(sink));
}

Result<std::string> DeviceOps::take_backup(const std::string& path)
{
    using R = Result<std::string>;
    auto made = core_.call_spoke("backup", "create", JValue::object(), 60);
    if (!made.ok()) return R::fail(made.error);
    const std::string name = (*made).get_string("name");
    JValue args = JValue::object();
    args.set("name", JValue(name));
    auto got = core_.call_spoke("backup", "export", args, 60);
    if (!got.ok()) return R::fail(got.error);
    auto blob = crypto::base64_decode((*got).get_string("data"));
    if (!blob.ok()) return R::fail(blob.error);
    if (crypto::sha256(*blob).hex() != (*made).get_string("sha256")) return R::fail(Errc::Corrupt, "the backup changed on its way", "backup");
    Error e = AtomicFile::write(core_.filesystem(), path, *blob);
    return e.ok() ? R::good(name) : R::fail(e);
}

Error DeviceOps::restore(const std::string& path)
{
    auto size = core_.filesystem().file_size(path);
    if (!size.ok()) return size.error;
    if (*size > 2 * 1024 * 1024) return Error::make(Errc::BudgetExceeded, "the archive is too large", "restore");
    auto blob = core_.filesystem().read(path);
    if (!blob.ok()) return blob.error;
    JValue args = JValue::object();
    args.set("data", JValue(crypto::base64_encode(*blob)));
    return core_.call_spoke("backup", "restore-data", args, 120).error;
}

Error DeviceOps::factory_reset(const std::string& actor)
{
    if (updating()) return Error::make(Errc::Busy, "an update is in progress", "factory reset");
    Error e = core_.pst().order_factory_reset();
    if (!e.ok()) return e;
    core_.log().critical("istate", "FACTORY RESET ordered by " + actor + "; restarting");
    restart_at_ns_ = core_.clock().mono_ns() + kRestartDelay;
    return e;
}

Error DeviceOps::system_reset(const std::string& actor)
{
    if (updating()) return Error::make(Errc::Busy, "an update is in progress", "system reset");
    Error e = core_.pst().order_system_reset(actor);
    if (!e.ok()) return e;
    core_.log().warning("istate", "system reset ordered by " + actor + "; restarting");
    // Gone with the rest when it works; kept when it does not.
    core_.audit().append(actor, "configuration-ui", "reset", "{\"type\":\"system\",\"ordered\":true}", core_.clock());
    core_.audit().persist();
    restart_at_ns_ = core_.clock().mono_ns() + kRestartDelay;
    return e;
}

Error DeviceOps::power(const std::string& action, const std::string& actor)
{
    if (action != "reboot" && action != "poweroff") return Error::make(Errc::InvalidArgument, "action must be reboot or poweroff", "power");
    // An installed update, or one on trial, does not mind a restart; a
    // half-written slot does. If the OTA agent cannot be asked the request still
    // counts: a restart may be the cure.
    static const std::set<std::string> writing = {"verifying", "preparing", "writing-rootfs", "writing-boot", "finalizing"};
    auto st = core_.updates().status();
    Error e = Error::none();
    if (last_update().phase == UpdatePhase::Installing || (st.ok() && writing.count((*st).get_string("phase")))) e = Error::make(Errc::Busy, "an update is being installed", "power");
    auto note = [&] {
        JValue detail = JValue::object();
        detail.set("action", JValue(action));
        detail.set("ok", JValue(e.ok()));
        if (!e.ok()) detail.set("error", JValue(e.message));
        core_.audit().append(actor, "configuration-ui", "power", detail.dump(), core_.clock());
        core_.audit().persist();
        core_.timeline().append("power", actor, detail.dump(), core_.clock());
    };
    // On record before the shutdown begins; a refusal by systemd is added.
    note();
    if (!e.ok()) return e;
    core_.log().warning("istate", action + " ordered by " + actor);
    e = core_.platform().unit_start(action + ".target");
    if (!e.ok())
    {
        core_.log().error("istate", action + " refused: " + e.message);
        note();
    }
    return e;
}

void DeviceOps::tick()
{
    const uint64_t at = restart_at_ns_;
    if (at == 0 || core_.clock().mono_ns() < at) return;
    restart_at_ns_ = 0;
    Error e = core_.platform().unit_start("reboot.target");
    if (!e.ok()) core_.log().critical("istate", "cannot restart for the reset; it happens at the next restart: " + e.message);
}

UpdateReport DeviceOps::last_update() const
{
    return flow_.last();
}

bool DeviceOps::updating() const
{
    return flow_.active();
}

} // namespace istate
} // namespace instr
