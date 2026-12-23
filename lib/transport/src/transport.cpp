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
 * @file lib/transport/src/transport.cpp
 * @brief translation unit for the header-based shared plumbing
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/transport/transport.h"

namespace instr
{
/// @brief gRPC transport between the istate hub and daemon spokes (§3.1).
namespace transport
{

// Suite-wide proto schema version lives here (single point of truth for the
// registration handshake contract, REQ §3.1).
// kProtoSchemaVersion is defined in the header as constexpr.

} // namespace transport
} // namespace instr
