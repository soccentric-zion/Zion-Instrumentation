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
 * @file daemons/istate/src/package_source.cpp
 * @brief update packages on their way to the ota spoke, chunk by chunk (REQ §7.9)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/package_source.h"

#include <chrono>
#include <thread>

#include <cerrno>
#include <chrono>
#include <cstring>

#include "instr/common/crypto.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

FilePackageSource::FilePackageSource(const std::string& path) : path_(path), file_(std::fopen(path.c_str(), "rbe"))
{
}

FilePackageSource::~FilePackageSource()
{
    if (file_) std::fclose(file_);
}

Error FilePackageSource::seek(uint64_t offset)
{
    if (!file_) return Error::make(Errc::NotFound, "cannot open the package", path_);
    if (::fseeko(file_, off_t(offset), SEEK_SET) != 0) return Error::make(Errc::Io, std::strerror(errno), path_);
    return Error::none();
}

Result<std::string> FilePackageSource::read(size_t max)
{
    if (!file_) return Result<std::string>::fail(Errc::NotFound, "cannot open the package", path_);
    std::string out(max, '\0');
    out.resize(std::fread(&out[0], 1, max, file_));
    if (out.empty() && std::ferror(file_)) return Result<std::string>::fail(Errc::Io, "read failed", path_);
    return Result<std::string>::good(std::move(out));
}

Result<std::string> TransferTable::offer(std::shared_ptr<PackageSource> source)
{
    uint8_t raw[16];
    Error e = crypto::random_bytes(raw, sizeof(raw));
    if (!e.ok()) return Result<std::string>::fail(e);
    const std::string id = crypto::hex_encode(std::string(reinterpret_cast<const char*>(raw), sizeof(raw)));
    auto t = std::make_shared<Transfer>();
    t->source = std::move(source);
    std::lock_guard<std::mutex> lk(mu_);
    transfers_[id] = t;
    return Result<std::string>::good(id);
}

Error TransferTable::serve(const std::string& id, uint64_t offset, const WriteFn& write)
{
    std::shared_ptr<Transfer> t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = transfers_.find(id);
        if (it == transfers_.end()) return Error::make(Errc::NotFound, "no such transfer", "package");
        t = it->second;
    }
    const uint64_t mine = ++t->generation;
    bool positioned = false;
    while (true)
    {
        Result<std::string> chunk;
        {
            std::lock_guard<std::mutex> lk(t->use);
            if (t->closed || t->generation != mine) return Error::make(Errc::Unavailable, "transfer withdrawn", "package");
            if (!positioned)
            {
                Error e = t->source->seek(offset);
                if (!e.ok()) return e;
                positioned = true;
            }
            chunk = t->source->read(kPackageChunk);
        }
        if (!chunk.ok()) return chunk.error;
        if (chunk->empty()) return Error::none();
        if (!write(*chunk)) return Error::make(Errc::Unavailable, "the ota daemon stopped reading", "package");
    }
}

void TransferTable::withdraw(const std::string& id, const std::function<void()>& unblock)
{
    std::shared_ptr<Transfer> t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = transfers_.find(id);
        if (it == transfers_.end()) return;
        t = it->second;
        transfers_.erase(it);
    }
    t->closed = true;
    // Not a timed_mutex: the thread sanitizer does not know its try_lock_for().
    std::unique_lock<std::mutex> lk(t->use, std::try_to_lock);
    for (int i = 0; i < 500 && !lk.owns_lock(); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        (void)lk.try_lock();
    }
    if (lk.owns_lock()) return;
    if (unblock) unblock();
    lk.lock();
}

} // namespace istate
} // namespace instr
