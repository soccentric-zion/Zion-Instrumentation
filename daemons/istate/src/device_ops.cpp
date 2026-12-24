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
 * @file daemons/istate/src/device_ops.cpp
 * @brief what HQ may have done to this device: update, backup, restore, factory reset (REQ §7.9, §7.10, §6.1)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/device_ops.h"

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
