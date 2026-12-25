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
#include <sys/types.h>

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

/// @brief A program that keeps running while its output is read line by line, without waiting.
///
/// Like run_process() no shell is involved. The program is killed with the object.
class FollowedProcess
{
  public:
    /// @brief Start the program.
    /// @param argv Program (looked up in PATH) and its arguments.
    explicit FollowedProcess(const std::vector<std::string>& argv);
    /// @brief Stop the program.
    ~FollowedProcess();
    FollowedProcess(const FollowedProcess&) = delete;
    FollowedProcess& operator=(const FollowedProcess&) = delete;

    /// @brief Take the complete lines written since the last call.
    /// @param out Receives the lines.
    /// @return False once the program has ended (or never started) and all output was read.
    bool read_lines(std::vector<std::string>* out);

  private:
    int fd_ = -1; ///< Its stdout; declared first, starting the program sets it.
    pid_t pid_ = -1; ///< The program, -1 when it did not start.
    std::string partial_; ///< A line still being written.
};

} // namespace instr
