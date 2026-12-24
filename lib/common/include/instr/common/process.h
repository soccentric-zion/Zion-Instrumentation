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
 * @file lib/common/include/instr/common/process.h
 * @brief Run a program from an argument list, never through a shell.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace instr
{

/// @brief Run a program and wait for it.
///
/// The arguments reach the program exactly as given: no shell is involved, so
/// nothing in them can be interpreted. stdin and stderr are /dev/null.
/// @param argv Program (looked up in PATH) and its arguments.
/// @param out Receives stdout when not null; otherwise stdout is discarded.
/// @param max_out Bytes of stdout kept; the rest is read and dropped.
/// @return The exit status, or -1 when the program could not run or was killed.
int run_process(const std::vector<std::string>& argv, std::string* out = nullptr, size_t max_out = 16u << 20);

} // namespace instr
