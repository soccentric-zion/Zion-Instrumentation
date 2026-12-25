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

/// @brief Start a program with stdin and stderr on /dev/null.
/// @param argv Program (looked up in PATH) and its arguments.
/// @param out_fd Receives the reading end of its stdout; null discards the output.
/// @return The process id, or -1.
static pid_t spawn(const std::vector<std::string>& argv, int* out_fd)
{
    if (argv.empty()) return -1;
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    int pipe_fd[2] = {-1, -1};
    if (out_fd && ::pipe2(pipe_fd, O_CLOEXEC) != 0) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (out_fd) { posix_spawn_file_actions_adddup2(&fa, pipe_fd[1], STDOUT_FILENO); }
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
    if (out_fd) ::close(pipe_fd[1]);
    if (rc != 0)
    {
        if (out_fd) ::close(pipe_fd[0]);
        return -1;
    }
    if (out_fd) *out_fd = pipe_fd[0];
    return pid;
}

/// @brief Run a program and wait for it.
/// @param argv Program (looked up in PATH) and its arguments.
/// @param out Receives stdout when not null; otherwise stdout is discarded.
/// @param max_out Bytes of stdout kept; the rest is read and dropped.
/// @return The exit status, or -1 when the program could not run or was killed.
int run_process(const std::vector<std::string>& argv, std::string* out, size_t max_out)
{
    int fd = -1;
    const pid_t pid = spawn(argv, out ? &fd : nullptr);
    if (pid < 0) return -1;
    if (out)
    {
        out->clear();
        char buf[4096];
        ssize_t n;
        while ((n = ::read(fd, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
            if (n > 0 && out->size() < max_out) out->append(buf, std::min(size_t(n), max_out - out->size()));
        ::close(fd);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/// @brief Start the program.
/// @param argv Program (looked up in PATH) and its arguments.
FollowedProcess::FollowedProcess(const std::vector<std::string>& argv) : pid_(spawn(argv, &fd_))
{
    if (fd_ >= 0) ::fcntl(fd_, F_SETFL, O_NONBLOCK);
}

/// @brief Stop the program.
FollowedProcess::~FollowedProcess()
{
    if (fd_ >= 0) ::close(fd_);
    if (pid_ < 0) return;
    ::kill(pid_, SIGKILL);
    while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
}

/// @brief Take the complete lines written since the last call.
/// @param out Receives the lines.
/// @return False once the program has ended (or never started) and all output was read.
bool FollowedProcess::read_lines(std::vector<std::string>* out)
{
    if (fd_ < 0) return false;
    char buf[16384];
    // Bounded, so a program that writes without end cannot hold the caller; the rest waits in the pipe.
    for (size_t taken = 0; taken < (4u << 20);)
    {
        const ssize_t n = ::read(fd_, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == EAGAIN;
        if (n == 0) return false;
        taken += size_t(n);
        partial_.append(buf, size_t(n));
        size_t pos = 0;
        for (size_t nl; (nl = partial_.find('\n', pos)) != std::string::npos; pos = nl + 1) out->push_back(partial_.substr(pos, nl - pos));
        partial_.erase(0, pos);
    }
    return true;
}

} // namespace instr
