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
 * @file test/support/hammer.h
 * @brief run functions against each other on threads of their own, for the thread sanitizer
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <atomic>
#include <functional>
#include <thread>
#include <vector>

namespace instr_test
{
/// @brief Run each function over and over, all at once.
inline void hammer(const std::vector<std::function<void(int)>>& work, int rounds)
{
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (const auto& f : work)
        threads.emplace_back([&go, f, rounds] {
            while (!go) std::this_thread::yield();
            for (int i = 0; i < rounds; ++i) f(i);
        });
    go = true;
    for (auto& t : threads) t.join();
}
} // namespace instr_test
