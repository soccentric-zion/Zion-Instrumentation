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
 * @file daemons/istate/include/instr/istate/provisioning.h
 * @brief provisioning state machine (REQ §6.2)
 *
 * Virgin detection → default generation → entropy check → WireGuard keypair
 * generated on device (private key never leaves) → factory-signed enrollment
 * → HQ returns tunnel configuration → operational. Key rotation without a
 * site visit: regenerate, re-enroll, no factory involvement.
 *
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <mutex>
#include <string>

#include "instr/common/error.h"
#include "instr/istate/pst.h"
#include "instr/platform/platform.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief Who this device is.
struct DeviceIdentity
{
    std::string serial;            ///< SOM serial number, or a generated id.
    std::string hw_revision;       ///< Board revision; empty when not known.
    std::string board_variant;     ///< "kv260" / "kr260"; empty when not known.
    bool generated = false;        ///< The board has no readable serial: the id was made on first boot.
};

/// @brief Establishes the device identity without factory files, network or HQ.
///
/// The SOM EEPROM decides. What it said is remembered in
/// /pst/factory/device-id, which survives every reset, so that one failed read
/// does not turn the device into a stranger. A board without a serial gets a
/// random id, once, kept in the same file.
class Provisioner
{
  public:
    /// @brief Lifecycle state.
    enum class State
    {
        Virgin,        ///< No identity yet.
        Operational,   ///< Usable. Pairing with HQ is a separate matter.
    };
    /// @brief Canonical name of a state.
    /// @param s State to name.
    const char* state_name(State s) const;

    /// @brief Bind to storage and platform.
    /// @param pst /pst store.
    /// @param plat Board identity and entropy.
    Provisioner(PstStore& pst, platform::IPlatform& plat) : pst_(pst), plat_(plat)
    {
    }

    /// @brief Current lifecycle state.
    State state() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return state_;
    }
    /// @brief The established identity.
    DeviceIdentity identity() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return identity_;
    }

    /// @brief Read or make the identity; runs on every start.
    /// @return ok(), also when it could not be remembered on a board that has its own; an error
    ///         when a generated id is needed and cannot be made or stored.
    Error establish_identity();

  private:
    PstStore& pst_;                ///< /pst store (not owned).
    platform::IPlatform& plat_;     ///< Board identity and entropy (not owned).
    mutable std::mutex mu_;        ///< Guards the two below: handlers may ask while the device still starts.
    State state_ = State::Virgin;  ///< Lifecycle state.
    DeviceIdentity identity_;      ///< Established identity.
};

} // namespace istate
} // namespace instr
