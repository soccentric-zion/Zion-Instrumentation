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
 * @file lib/platform/src/fru.cpp
 * @brief Board area parser for IPMI FRU EEPROMs.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/platform/fru.h"

#include <cstdint>

namespace instr
{
namespace platform
{
namespace
{

/// @brief True when the bytes [off, off + len) add up to zero, as the format demands.
bool sums_to_zero(const std::string& s, size_t off, size_t len)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum = uint8_t(sum + uint8_t(s[off + i]));
    return sum == 0;
}

/// @brief Decode packed 6-bit ASCII (four characters in three bytes).
std::string six_bit(const std::string& raw)
{
    std::string out;
    uint32_t bits = 0;
    int have = 0;
    for (char c : raw)
    {
        bits |= uint32_t(uint8_t(c)) << have;
        for (have += 8; have >= 6; have -= 6, bits >>= 6) out += char(0x20 + (bits & 0x3f));
    }
    return out;
}

/// @brief Drop padding; anything unprintable makes the field unusable.
std::string clean(std::string s)
{
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ')) s.pop_back();
    for (char c : s)
        if (uint8_t(c) < 0x20 || uint8_t(c) > 0x7e) return "";
    return s;
}

} // namespace

/// @copydoc parse_fru_board
Result<FruBoard> parse_fru_board(const std::string& data)
{
    using R = Result<FruBoard>;
    auto bad = [](const char* why) { return R::fail(Errc::Corrupt, why, "FRU"); };
    if (data.size() < 8 || data[0] != 1 || !sums_to_zero(data, 0, 8)) return bad("no valid FRU header");
    const size_t start = size_t(uint8_t(data[3])) * 8; // board area offset
    if (start == 0 || start + 8 > data.size()) return bad("no board area");
    const size_t len = size_t(uint8_t(data[start + 1])) * 8;
    if (data[start] != 1 || len < 8 || start + len > data.size() || !sums_to_zero(data, start, len)) return bad("damaged board area");

    FruBoard b;
    std::string unused;
    std::string* fields[] = {&b.manufacturer, &b.product, &b.serial, &b.part_number, &unused, &b.revision};
    size_t pos = start + 6; // version, length, language, three bytes of date
    const size_t end = start + len - 1;
    for (std::string* field : fields)
    {
        if (pos >= end) return bad("board area ends early");
        const uint8_t type_len = uint8_t(data[pos++]);
        if (type_len == 0xc1) break; // end of fields
        const size_t n = type_len & 0x3f;
        if (pos + n > end) return bad("field longer than its area");
        const std::string raw = data.substr(pos, n);
        pos += n;
        const int type = type_len >> 6;
        if (type == 3) *field = clean(raw);
        if (type == 2) *field = clean(six_bit(raw));
    }
    return R::good(b);
}

} // namespace platform
} // namespace instr
