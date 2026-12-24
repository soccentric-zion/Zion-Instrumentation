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
 * @file lib/common/src/process.cpp
 * @brief Run a program from an argument list, never through a shell.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/common/process.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>

extern char** environ;

namespace instr
{

/// @brief Run a program and wait for it.
/// @param argv Program (looked up in PATH) and its arguments.
/// @param out Receives stdout when not null; otherwise stdout is discarded.
/// @param max_out Bytes of stdout kept; the rest is read and dropped.
/// @return The exit status, or -1 when the program could not run or was killed.
int run_process(const std::vector<std::string>& argv, std::string* out, size_t max_out)
{
    if (argv.empty()) return -1;
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    int pipe_fd[2] = {-1, -1};
    if (out && ::pipe2(pipe_fd, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (out) { posix_spawn_file_actions_adddup2(&fa, pipe_fd[1], STDOUT_FILENO); }
    else { posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0); }
    // The daemons ignore SIGPIPE; the program gets the default back.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);

    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, args[0], &fa, &attr, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (out) ::close(pipe_fd[1]);
    if (rc != 0)
    {
        if (out) ::close(pipe_fd[0]);
        return -1;
    }
    if (out)
    {
        out->clear();
        char buf[4096];
        ssize_t n;
        while ((n = ::read(pipe_fd[0], buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
            if (n > 0 && out->size() < max_out) out->append(buf, std::min(size_t(n), max_out - out->size()));
        ::close(pipe_fd[0]);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

} // namespace instr
