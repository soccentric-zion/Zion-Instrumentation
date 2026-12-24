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
 * @file daemons/istate/src/provisioning.cpp
 * @brief istate provisioning state machine implementation (REQ §6.2): virgin detection, entropy check, on-device WireGuard keygen, factory-signed enrollment, and key rotation.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/provisioning.h"

#include <cstdio>

#include "instr/common/crypto.h"
#include "instr/common/json.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Where the identity is remembered; /pst/factory survives every reset.
static const char* const kDeviceId = "factory/device-id";

/// @brief Canonical name of a state.
/// @param s State to name.
const char* Provisioner::state_name(State s) const
{
    return s == State::Operational ? "operational" : "virgin";
}

/// @copydoc Provisioner::establish_identity
Error Provisioner::establish_identity()
{
    DeviceIdentity known;
    std::string stored;
    if (auto text = pst_.read_protected(kDeviceId); text.ok())
    {
        stored = *text;
        if (auto j = json_parse(stored); j.ok())
        {
            known.serial = j->get_string("serial");
            known.hw_revision = j->get_string("hw_revision");
            known.board_variant = j->get_string("board");
            known.generated = j->get_bool("generated");
        }
    }

    auto board = plat_.read_factory_identity();
    if (board.ok())
    {
        identity_ = DeviceIdentity{board->serial, board->hw_revision, board->board_variant, false};
        // The carrier can fail to answer on its own.
        if (identity_.board_variant.empty() && known.serial == identity_.serial) identity_.board_variant = known.board_variant;
    }
    else if (!known.serial.empty())
        identity_ = known;
    else
    {
        if (!plat_.entropy_available()) return Error::make(Errc::Unavailable, "no entropy for a device id", "identity");
        uint8_t raw[8];
        if (Error e = crypto::random_bytes(raw, sizeof raw); !e.ok()) return e;
        char hex[2 * sizeof raw + 1];
        for (size_t i = 0; i < sizeof raw; ++i) std::snprintf(hex + 2 * i, 3, "%02x", raw[i]);
        identity_ = DeviceIdentity{std::string("gen-") + hex, "", "", true};
    }

    JValue o = JValue::object();
    o.set("serial", JValue(identity_.serial));
    o.set("hw_revision", JValue(identity_.hw_revision));
    o.set("board", JValue(identity_.board_variant));
    o.set("generated", JValue(identity_.generated));
    if (o.dump() != stored)
    {
        Error e = pst_.write_protected(kDeviceId, o.dump());
        // An id that changes with every boot is worse than none.
        if (!e.ok() && identity_.generated)
        {
            identity_ = DeviceIdentity();
            return e;
        }
    }
    state_ = State::Operational;
    return Error::none();
}

} // namespace istate
} // namespace instr
