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
 * @file daemons/istate/include/instr/istate/hub_server.h
 * @brief Unix-socket front end of the hub: one gRPC server per socket, socket ownership, and peer authentication by uid.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "instr/common/log.h"

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

/// @brief One socket served by istate, and who may use it.
struct HubEndpoint
{
    std::string name;              ///< Socket name: "<name>.sock".
    grpc::Service* service = nullptr; ///< The only service reachable through this socket.
    std::string user;              ///< Owner of the socket file.
    std::string group;             ///< Group of the socket file.
    bool only_owner = false;       ///< Accept connections from `user` (and root) only.
};

/// @brief Serves each hub service on its own Unix socket.
///
/// Every socket has its own gRPC server, so a peer that can open one socket
/// cannot call a service that belongs to another. Connections are accepted
/// here rather than by gRPC because gRPC does not expose the peer's uid.
class HubServer
{
  public:
    /// @brief Bind the sockets and start serving.
    /// @param run_dir Directory holding the sockets.
    /// @param endpoints Sockets to serve.
    /// @param log Logger (not owned).
    /// @return The running server, or nullptr when a socket could not be served.
    static std::unique_ptr<HubServer> start(const std::string& run_dir, const std::vector<HubEndpoint>& endpoints, Logger& log);
    ~HubServer();
    HubServer(const HubServer&) = delete;
    HubServer& operator=(const HubServer&) = delete;

    /// @brief Stop accepting, remove the sockets and cancel calls still open at @p deadline.
    /// @param deadline When open streams are cancelled.
    void Shutdown(std::chrono::system_clock::time_point deadline = std::chrono::system_clock::now() + std::chrono::seconds(1));
    /// @brief Wait until every server has stopped.
    void Wait();

  private:
    /// @brief A bound socket and the server behind it.
    struct Listener
    {
        std::string name;                      ///< Endpoint name.
        std::string path;                      ///< Socket path.
        int fd = -1;                           ///< Listening descriptor.
        bool only_owner = false;               ///< Peer uid is checked.
        uid_t owner = 0;                       ///< Accepted peer uid.
        std::unique_ptr<grpc::Server> server;  ///< Server for this socket.
    };
    explicit HubServer(Logger& log) : log_(log)
    {
    }
    /// @brief Bind one endpoint and start its server.
    bool open(const std::string& run_dir, const HubEndpoint& ep);
    /// @brief Accept loop, one thread for every socket.
    void accept_loop();
    /// @brief Accept one connection and hand it to gRPC if the peer is allowed.
    void accept_one(Listener& l);

    Logger& log_;                      ///< Logger (not owned).
    std::vector<Listener> listeners_;  ///< Served sockets.
    int wake_fd_ = -1;                 ///< eventfd that ends the accept loop.
    std::thread thread_;               ///< Runs accept_loop().
    size_t unowned_ = 0;               ///< Sockets whose ownership could not be set.
};

} // namespace istate
} // namespace instr
