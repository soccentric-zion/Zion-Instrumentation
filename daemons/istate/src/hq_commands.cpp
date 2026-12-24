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
 * @file daemons/istate/src/hq_commands.cpp
 * @brief Commands from HQ: ledger, queue and dispatch.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hq_commands.h"

#include "instr/common/atomic_file.h"
#include "instr/common/crypto.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{
constexpr size_t kLedgerEntries = 256;     ///< Finished commands remembered.
constexpr size_t kMaxUnfinished = 32;      ///< Commands waiting for a result.
constexpr size_t kMaxIdBytes = 200;        ///< Longest command_id accepted.
constexpr size_t kMaxErrorBytes = 1024;    ///< Longest reason stored and sent.
} // namespace

/// @brief Bind the queue to its ledger file.
HqCommands::HqCommands(IFileSystem& fs, std::string path, HqCommandContext& ctx, AckFn ack, Logger& log) : fs_(fs), path_(std::move(path)), ctx_(ctx), ack_(std::move(ack)), log_(log)
{
}

HqCommands::~HqCommands()
{
    stop();
}

/// @brief Set the handler for a kind of command.
void HqCommands::set_handler(Kind kind, HqCommandHandler handler)
{
    handlers_[kind] = std::move(handler);
}

/// @brief Read the ledger, resume unfinished commands and start the command thread.
void HqCommands::start()
{
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return;
    load();
    for (const Entry& e : entries_)
        if (!e.finished) queue_.emplace_back(e.id, true);
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

/// @brief Stop the command thread after the running handler returns.
void HqCommands::stop()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        running_ = false;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

/// @brief Take a command received from HQ.
void HqCommands::receive(const zionhq::agent::Command& cmd, int64_t now_unix_ms)
{
    const std::string& id = cmd.command_id();
    if (id.empty() || id.size() > kMaxIdBytes)
    {
        log_.warning("istate", "HQ command without a usable id ignored");
        return;
    }
    if (id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789:._-") != std::string::npos)
    {
        log_.warning("istate", "HQ command with a malformed id refused");
        Entry bad;
        bad.id = id;
        bad.error = "bad command_id";
        ack(bad);
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (const Entry* known = find(id))
    {
        log_.info("istate", "HQ command " + id + " repeated: not run again");
        if (known->finished) ack(*known);
        return;
    }
    Entry e;
    e.id = id;
    size_t unfinished = 0;
    for (const Entry& x : entries_) unfinished += x.finished ? 0 : 1;
    if (cmd.expires_at_unix_ms() != 0 && now_unix_ms > cmd.expires_at_unix_ms())
    {
        e.finished = true;
        e.error = "expired";
    }
    else if (!handlers_.count(cmd.kind_case()))
    {
        e.finished = true;
        e.error = "unsupported command";
    }
    else if (unfinished >= kMaxUnfinished)
    {
        // Not recorded: HQ may send it again once the device has caught up.
        e.finished = true;
        e.error = "too many commands waiting";
        ack(e);
        return;
    }
    else { cmd.SerializeToString(&e.command); }

    entries_.push_back(e);
    for (auto it = entries_.begin(); entries_.size() > kLedgerEntries && it != entries_.end();) it = it->finished ? entries_.erase(it) : it + 1;
    // On disk before it runs: after a power cut it is resumed, never forgotten
    // and never started a second time from the beginning.
    const Error saved = save();
    if (!saved.ok())
    {
        log_.error("istate", "HQ command " + id + " refused, ledger not writable: " + saved.str());
        entries_.pop_back();
        e.finished = true;
        e.ok = false;
        e.error = "device storage error";
        ack(e);
        return;
    }
    if (e.finished)
    {
        log_.warning("istate", "HQ command " + id + " refused: " + e.error);
        ack(e);
        return;
    }
    queue_.emplace_back(id, false);
    cv_.notify_all();
}

/// @brief Record the result of an unfinished command and queue its ack.
void HqCommands::finish(const std::string& command_id, const CommandOutcome& outcome)
{
    if (!outcome.finished) return;
    std::lock_guard<std::mutex> lk(mu_);
    Entry* e = find(command_id);
    if (!e || e->finished) return;
    e->finished = true;
    e->ok = outcome.ok;
    e->error = outcome.ok ? "" : outcome.error.substr(0, kMaxErrorBytes);
    e->command.clear();
    log_.info("istate", "HQ command " + command_id + (e->ok ? " done" : " failed: " + e->error));
    // Ack first: a power cut between the two resumes the command and answers
    // again, the other order could leave HQ without an answer.
    ack(*e);
    const Error saved = save();
    if (!saved.ok()) log_.error("istate", "HQ command ledger not written: " + saved.str());
}

/// @brief Forget every command.
void HqCommands::clear()
{
    std::lock_guard<std::mutex> lk(mu_);
    entries_.clear();
    queue_.clear();
    (void)save();
}

HqCommands::Entry* HqCommands::find(const std::string& id)
{
    for (Entry& e : entries_)
        if (e.id == id) return &e;
    return nullptr;
}

/// @brief Command thread: one command at a time, in order of arrival.
void HqCommands::run()
{
    std::unique_lock<std::mutex> lk(mu_);
    while (true)
    {
        cv_.wait(lk, [this] { return !running_ || !queue_.empty(); });
        if (!running_) return;
        const auto [id, resumed] = queue_.front();
        queue_.pop_front();
        const Entry* e = find(id);
        zionhq::agent::Command cmd;
        if (!e || e->finished) continue;
        const bool readable = cmd.ParseFromString(e->command);
        const auto handler = handlers_.find(cmd.kind_case());
        lk.unlock();
        CommandOutcome out;
        if (!readable || handler == handlers_.end()) { out = CommandOutcome::failure("unsupported command"); }
        else
        {
            log_.info("istate", "HQ command " + id + (resumed ? " resumed" : " started"));
            try
            {
                out = handler->second(cmd, resumed, ctx_);
            }
            catch (const std::exception& ex)
            {
                out = CommandOutcome::failure(std::string("internal error: ") + ex.what());
            }
        }
        // Interrupted by our own shutdown: no verdict, it resumes at the next start.
        if (out.finished && (out.ok || !ctx_.stopping())) finish(id, out);
        lk.lock();
    }
}

/// @brief Queue an ack for a finished entry.
void HqCommands::ack(const Entry& e)
{
    zionhq::agent::CommandAck a;
    a.set_command_id(e.id);
    a.set_success(e.ok);
    a.set_error(e.error);
    ack_(a);
}

/// @brief Write the ledger.
Error HqCommands::save()
{
    JValue list = JValue::array();
    for (const Entry& e : entries_)
    {
        JValue o = JValue::object();
        o.set("id", JValue(e.id));
        o.set("finished", JValue(e.finished));
        o.set("ok", JValue(e.ok));
        o.set("error", JValue(e.error));
        o.set("command", JValue(crypto::base64_encode(e.command)));
        list.push(o);
    }
    return AtomicFile::write_protected(fs_, path_, list.dump());
}

/// @brief Read the ledger; an unreadable one is reported and started afresh.
void HqCommands::load()
{
    entries_.clear();
    queue_.clear();
    if (!fs_.exists(path_)) return;
    auto text = AtomicFile::read_protected(fs_, path_);
    auto j = text.ok() ? json_parse(*text) : Result<JValue>::fail(text.error);
    if (!j.ok() || !(*j).is_array())
    {
        log_.error("istate", "HQ command ledger unreadable; repeated commands cannot be recognised");
        return;
    }
    for (const JValue& o : (*j).items())
    {
        Entry e;
        e.id = o.get_string("id");
        e.finished = o.get_bool("finished");
        e.ok = o.get_bool("ok");
        e.error = o.get_string("error");
        auto cmd = crypto::base64_decode(o.get_string("command"));
        if (cmd.ok()) e.command = *cmd;
        if (!e.id.empty()) entries_.push_back(std::move(e));
    }
}

} // namespace istate
} // namespace instr
