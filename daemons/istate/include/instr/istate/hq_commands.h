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
 * @file daemons/istate/include/instr/istate/hq_commands.h
 * @brief Commands from HQ: run once per command_id across restarts, refused when expired, always answered.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "instr/common/filesystem.h"
#include "instr/common/json.h"
#include "instr/common/log.h"
#include "instr/istate/http_transfer.h"
#include "zionhq/agent.pb.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief What a command handler reports back.
struct CommandOutcome
{
    bool finished = true;   ///< False: the result comes later through HqCommandContext::finish().
    bool ok = false;        ///< Success, when finished.
    std::string error;      ///< Reason, when finished and not ok.

    /// @brief The command is done.
    static CommandOutcome success()
    {
        return {true, true, ""};
    }
    /// @brief The command failed.
    /// @param why Reason sent to HQ.
    static CommandOutcome failure(std::string why)
    {
        return {true, false, std::move(why)};
    }
    /// @brief The command goes on after the handler returns, possibly across a reboot.
    static CommandOutcome later()
    {
        return {false, false, ""};
    }
};

/// @brief What a command handler may use. Every call is safe from any thread.
class HqCommandContext
{
  public:
    virtual ~HqCommandContext() = default;

    /// @brief Run an operation on a spoke and wait for its answer.
    /// @param daemon Spoke name.
    /// @param op Operation in that spoke's command table.
    /// @param args Operation arguments, a JSON object.
    /// @param timeout_s How long to wait for the answer.
    /// @return The answer's data, or the spoke's error.
    virtual Result<JValue> relay(const std::string& daemon, const std::string& op, const JValue& args, double timeout_s) = 0;
    /// @brief Fetch a file over HTTPS; see HttpTransfer::download().
    virtual Error download(const DownloadRequest& req, const HttpTransfer::Progress& progress) = 0;
    /// @brief Ask HQ for a signed URL and upload a backup there. Waits while the link is down.
    /// @param command_id Command this upload answers.
    /// @param path File to send.
    /// @return ok() once HQ's storage has accepted the file.
    virtual Error upload_backup(const std::string& command_id, const std::string& path) = 0;
    /// @brief Directory for downloads, on /pst and private to istate.
    virtual std::string transfer_dir() const = 0;
    /// @brief Queue update progress for HQ (durable).
    virtual void report_update(const zionhq::agent::UpdateProgress& progress) = 0;
    /// @brief Report the result of a command whose handler returned later().
    virtual void finish(const std::string& command_id, const CommandOutcome& outcome) = 0;
    /// @brief True once istate is shutting down; return promptly, the command is run again at the next start.
    virtual bool stopping() const = 0;
};

/// @brief Runs one kind of command on the command thread.
///
/// @p resumed is true when istate restarted (perhaps after a reboot) before the
/// command had a result: look at what is already done rather than starting over.
/// Unfinished commands are resumed at every start, those that returned later()
/// included.
using HqCommandHandler = std::function<CommandOutcome(const zionhq::agent::Command& cmd, bool resumed, HqCommandContext& ctx)>;

/// @brief The command queue and its ledger.
class HqCommands
{
  public:
    using Kind = zionhq::agent::Command::KindCase;
    /// @brief Queues an ack so that it survives a restart.
    using AckFn = std::function<void(const zionhq::agent::CommandAck&)>;

    /// @brief Bind the queue to its ledger file.
    /// @param fs Storage backend.
    /// @param path Ledger file.
    /// @param ctx Given to every handler.
    /// @param ack Durable ack sink.
    /// @param log Logger.
    HqCommands(IFileSystem& fs, std::string path, HqCommandContext& ctx, AckFn ack, Logger& log);
    ~HqCommands();

    /// @brief Set the handler for a kind of command. Call before start().
    /// @param kind Command kind.
    /// @param handler Handler.
    void set_handler(Kind kind, HqCommandHandler handler);
    /// @brief Read the ledger, resume unfinished commands and start the command thread.
    void start();
    /// @brief Stop the command thread after the running handler returns.
    void stop();

    /// @brief Take a command received from HQ.
    ///
    /// A command_id already in the ledger is never run again: a finished one is
    /// answered with its recorded result, an unfinished one is left to finish.
    /// @param cmd Command.
    /// @param now_unix_ms Current time on HQ's clock.
    void receive(const zionhq::agent::Command& cmd, int64_t now_unix_ms);
    /// @brief Record the result of an unfinished command and queue its ack.
    /// @param command_id Command.
    /// @param outcome Result.
    void finish(const std::string& command_id, const CommandOutcome& outcome);
    /// @brief Forget every command (the device was unpaired or reset).
    void clear();

  private:
    /// @brief One ledger entry.
    struct Entry
    {
        std::string id;        ///< command_id.
        bool finished = false; ///< Has a result.
        bool ok = false;       ///< Result.
        std::string error;     ///< Result reason.
        std::string command;   ///< Serialized command while unfinished.
    };
    Entry* find(const std::string& id);
    Error save();
    void load();
    void run();
    void ack(const Entry& e);

    IFileSystem& fs_;                          ///< Storage backend.
    std::string path_;                         ///< Ledger file.
    HqCommandContext& ctx_;                    ///< Given to handlers.
    AckFn ack_;                                ///< Durable ack sink.
    Logger& log_;                              ///< Logger.
    std::map<Kind, HqCommandHandler> handlers_; ///< One per kind.

    std::mutex mu_;                            ///< Guards everything below.
    std::condition_variable cv_;               ///< Wakes the command thread.
    std::deque<Entry> entries_;                ///< Ledger, oldest first.
    std::deque<std::pair<std::string, bool>> queue_; ///< command_id, resumed.
    bool running_ = false;                     ///< Thread should run.
    std::thread thread_;                       ///< Command thread.
};

} // namespace istate
} // namespace instr
