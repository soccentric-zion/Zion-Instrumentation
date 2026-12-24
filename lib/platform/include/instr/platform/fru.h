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
 * @file lib/platform/include/instr/platform/fru.h
 * @brief Reads the board area of an IPMI FRU EEPROM, the format of the Kria SOM and carrier cards.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <string>

#include "instr/common/error.h"

namespace instr
{
namespace platform
{

/// @brief Board area fields that identify a card.
struct FruBoard
{
    std::string manufacturer; ///< "XILINX" on Kria.
    std::string product;      ///< "SMK-K26-..." on the SOM, "SCK-KV-G" / "SCK-KR-G" on the carriers.
    std::string serial;       ///< Card serial number.
    std::string part_number;  ///< Part number.
    std::string revision;     ///< Board revision (first custom field); may be empty.
};

/// @brief Parse the board area of a FRU image.
/// @param data EEPROM content from offset 0; anything after the board area is ignored.
/// @return The fields, or Corrupt when a header, length or checksum is wrong.
Result<FruBoard> parse_fru_board(const std::string& data);

} // namespace platform
} // namespace instr
