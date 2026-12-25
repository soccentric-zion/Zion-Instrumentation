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
 * @file test/support/slow_fs.h
 * @brief Real files on a disk that is as slow as a card under a running system update
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */
#pragma once
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "instr/common/filesystem.h"

namespace instr_test
{
/// @brief NativeFileSystem whose every operation takes delay_ms longer.
struct SlowFs : instr::NativeFileSystem
{
    std::atomic<int> delay_ms{0};       ///< Added to each operation.
    std::atomic<bool> full{false};      ///< Writing fails, as on a full disk.
    std::atomic<uint64_t> slowed{0};    ///< Operations that were delayed.

    bool exists(const std::string& path) override
    {
        wait();
        return NativeFileSystem::exists(path);
    }
    instr::Result<std::string> read(const std::string& path) override
    {
        wait();
        return NativeFileSystem::read(path);
    }
    instr::Error write(const std::string& path, const std::string& data, bool append = false) override
    {
        wait();
        if (full) return instr::Error::make(instr::Errc::Io, "no space", path);
        return NativeFileSystem::write(path, data, append);
    }
    instr::Error mkdirs(const std::string& path) override
    {
        wait();
        return NativeFileSystem::mkdirs(path);
    }
    instr::Error remove(const std::string& path, bool recursive = false) override
    {
        wait();
        return NativeFileSystem::remove(path, recursive);
    }
    instr::Error rename(const std::string& from, const std::string& to) override
    {
        wait();
        return NativeFileSystem::rename(from, to);
    }
    instr::Result<std::vector<std::string>> list_dir(const std::string& path) override
    {
        wait();
        return NativeFileSystem::list_dir(path);
    }
    instr::Result<uint64_t> file_size(const std::string& path) override
    {
        wait();
        return NativeFileSystem::file_size(path);
    }
    instr::Error fsync_path(const std::string& path) override
    {
        wait();
        return NativeFileSystem::fsync_path(path);
    }

  private:
    void wait()
    {
        const int ms = delay_ms;
        if (ms <= 0) return;
        ++slowed;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
};
} // namespace instr_test
