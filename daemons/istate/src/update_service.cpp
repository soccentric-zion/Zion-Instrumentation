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
 * @file daemons/istate/src/update_service.cpp
 * @brief OS updates as istate offers them: status, upload and actions, all relayed to the ota spoke (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/update_service.h"

#include <set>

#include "instr/istate/core.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

Result<JValue> UpdateService::status()
{
    return core_.call_spoke("ota", "status", JValue::object(), 15);
}

Result<JValue> UpdateService::upload(const std::string& filename, uint64_t size_bytes, const std::string& sha256, std::shared_ptr<PackageSource> source, const std::function<bool()>& keep_going, const std::function<void()>& unblock)
{
    auto id = transfers_.offer(std::move(source));
    if (!id.ok()) return Result<JValue>::fail(id.error);
    JValue args = JValue::object();
    args.set("transfer_id", JValue(*id));
    args.set("filename", JValue(filename));
    args.set("size_bytes", JValue(double(size_bytes)));
    args.set("sha256", JValue(sha256));
    // No fixed time limit: a slow link may need hours. The call ends with the
    // spoke's answer, with its session, or when the caller gives up.
    auto r = core_.call_spoke("ota", "upload", args, 0, keep_going);
    transfers_.withdraw(*id, unblock);
    return r;
}

Result<JValue> UpdateService::command(const std::string& op, const JValue& args)
{
    // Both read the whole package to check its signature.
    const bool slow = op == "install" || op == "inspect";
    return core_.call_spoke("ota", op, args, slow ? 400 : 15);
}

Result<JValue> UpdateService::action(const std::string& action, const std::string& package_id, const std::string& actor)
{
    static const std::set<std::string> known = {"install", "cancel", "reboot", "confirm", "rollback", "discard"};
    if (!known.count(action)) return Result<JValue>::fail(Errc::InvalidArgument, "action must be install, cancel, reboot, confirm, rollback or discard", "update");
    JValue args = JValue::object();
    if (action == "install" || action == "discard") args.set("package_id", JValue(package_id));
    auto r = command(action, args);
    JValue detail = JValue::object();
    detail.set("action", JValue(action));
    detail.set("package_id", JValue(package_id));
    detail.set("ok", JValue(r.ok()));
    if (!r.ok()) detail.set("error", JValue(r.error.message));
    core_.audit().append(actor, "configuration-ui", "update", detail.dump(), core_.clock());
    core_.audit().persist();
    core_.timeline().append("update", actor, detail.dump(), core_.clock());
    return r;
}

} // namespace istate
} // namespace instr
