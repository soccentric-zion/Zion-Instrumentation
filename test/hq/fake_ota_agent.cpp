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
 * @file test/hq/fake_ota_agent.cpp
 * @brief The fake Zion-OTA-Agent as a program, for test/hq/run.sh.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <csignal>

#include "support/fake_ota_agent.h"

/// @brief Serve until killed. Usage: fake_ota_agent SOCKET
int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    ::unlink(argv[1]); // left by a killed run
    instr_test::FakeOtaAgent agent{argv[1]};
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigprocmask(SIG_BLOCK, &s, nullptr);
    int sig = 0;
    return sigwait(&s, &sig);
}
