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
 * @file test/support/fru_image.h
 * @brief Builds IPMI FRU images the way the Kria EEPROMs are laid out. The values are made up.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <string>
#include <vector>

/// @brief A FRU image with one board area holding @p fields as 8-bit ASCII.
inline std::string fru_image(const std::vector<std::string>& fields)
{
    auto seal = [](std::string s) {
        unsigned char sum = 0;
        for (char c : s) sum = (unsigned char)(sum + (unsigned char)c);
        return s + char(0x100 - sum);
    };
    std::string area("\x01\x00\x19\x10\x20\x30", 6); // version, length, language, date
    for (const auto& f : fields) area += char(0xc0 | f.size()) + f;
    area += '\xc1';
    while (area.size() % 8 != 7) area += '\0';
    area[1] = char((area.size() + 1) / 8);
    return seal(std::string("\x01\x00\x00\x01\x00\x00\x00", 7)) + seal(area) + std::string(64, '\xff');
}

/// @brief Fields of a SOM: manufacturer, product, serial, part number, FRU file id, revision.
inline std::string som_image(const std::string& serial = "XFLTEST0001")
{
    return fru_image({"XILINX", "SMK-K26-XCL2G", serial, "5057-04", "", std::string("1\0\0\0", 4)}); // one byte alone would read as the end mark
}
