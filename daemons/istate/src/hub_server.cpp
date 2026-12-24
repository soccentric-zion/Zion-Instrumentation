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
 * @file daemons/istate/src/hub_server.cpp
 * @brief Unix-socket front end of the hub: binding, ownership, peer uid check and hand-over to gRPC.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/istate/hub_server.h"

#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <grpcpp/server_posix.h>

namespace instr
{
/// @brief istate: /pst owner, spoke orchestrator and HQ northbound bridge (R4, §7.1).
namespace istate
{

namespace
{

/// @brief Give a socket file to its user and group with mode 0660.
///
/// Where the user or group does not exist (a build host) or chown is refused,
/// the socket stays private to the user istate runs as: closed, never open.
/// @param path Socket file.
/// @param user Owner.
/// @param group Group.
/// @param log Logger.
/// @return True when the ownership was applied.
bool own_socket(const std::string& path, const std::string& user, const std::string& group, Logger& log)
{
    struct passwd* pw = ::getpwnam(user.c_str());
    struct group* gr = ::getgrnam(group.c_str());
    if (!pw || !gr)
    {
        ::chmod(path.c_str(), 0600);
        log.warning("istate", "socket " + path + " kept private: no such user '" + user + "' or group '" + group + "'");
        return false;
    }
    // Mode first: after the chown istate no longer owns the file.
    if (::chmod(path.c_str(), 0660) != 0 || ::chown(path.c_str(), pw->pw_uid, gr->gr_gid) != 0)
    {
        const std::string why = std::strerror(errno);
        ::chmod(path.c_str(), 0600);
        log.error("istate", "cannot give " + path + " to " + user + ":" + group + ": " + why + "; kept private");
        return false;
    }
    return true;
}

} // namespace

/// @brief Bind the sockets and start serving.
/// @param run_dir Directory holding the sockets.
/// @param endpoints Sockets to serve.
/// @param log Logger (not owned).
/// @return The running server, or nullptr when a socket could not be served.
std::unique_ptr<HubServer> HubServer::start(const std::string& run_dir, const std::vector<HubEndpoint>& endpoints, Logger& log)
{
    std::unique_ptr<HubServer> hub(new HubServer(log));
    hub->listeners_.reserve(endpoints.size());
    for (const auto& ep : endpoints)
        if (!hub->open(run_dir, ep)) return nullptr;
    if (hub->unowned_) log.warning("istate", std::to_string(hub->unowned_) + " of " + std::to_string(endpoints.size()) + " sockets do not have their own user");
    hub->wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (hub->wake_fd_ < 0) return nullptr;
    hub->thread_ = std::thread([h = hub.get()] { h->accept_loop(); });
    return hub;
}

/// @brief Stop and release everything.
HubServer::~HubServer()
{
    Shutdown();
    Wait();
}

/// @brief Bind one endpoint and start its server.
/// @param run_dir Directory holding the sockets.
/// @param ep Endpoint to serve.
/// @return True when the socket is listening.
bool HubServer::open(const std::string& run_dir, const HubEndpoint& ep)
{
    Listener l;
    l.name = ep.name;
    l.path = run_dir + "/" + ep.name + ".sock";
    l.only_owner = ep.only_owner;
    // Without the daemon's own user (a build host) the only acceptable peer is
    // the user istate itself runs as.
    struct passwd* pw = ::getpwnam(ep.user.c_str());
    l.owner = pw ? pw->pw_uid : ::geteuid();

    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (l.path.size() >= sizeof(addr.sun_path))
    {
        log_.error("istate", "socket path too long: " + l.path);
        return false;
    }
    std::memcpy(addr.sun_path, l.path.c_str(), l.path.size() + 1);

    l.fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (l.fd < 0) return false;
    ::unlink(l.path.c_str()); // left behind when istate was killed
    if (::bind(l.fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        log_.error("istate", "cannot bind " + l.path + ": " + std::strerror(errno));
        ::close(l.fd);
        return false;
    }
    // Ownership is final before listen(), so nobody can connect earlier.
    if (!own_socket(l.path, ep.user, ep.group, log_)) ++unowned_;

    grpc::ServerBuilder builder;
    builder.RegisterService(ep.service);
    l.server = builder.BuildAndStart();
    if (!l.server || ::listen(l.fd, 16) != 0)
    {
        log_.error("istate", "cannot serve " + l.path);
        ::close(l.fd);
        ::unlink(l.path.c_str());
        return false;
    }
    listeners_.push_back(std::move(l));
    return true;
}

/// @brief Accept loop, one thread for every socket.
void HubServer::accept_loop()
{
    std::vector<struct pollfd> fds;
    for (const auto& l : listeners_) fds.push_back({l.fd, POLLIN, 0});
    fds.push_back({wake_fd_, POLLIN, 0});
    while (true)
    {
        if (::poll(fds.data(), fds.size(), -1) < 0)
        {
            if (errno == EINTR) continue;
            log_.critical("istate", std::string("hub accept loop failed: ") + std::strerror(errno));
            return;
        }
        if (fds.back().revents) return;
        for (size_t i = 0; i < listeners_.size(); ++i)
            if (fds[i].revents) accept_one(listeners_[i]);
    }
}

/// @brief Accept one connection and hand it to gRPC if the peer is allowed.
/// @param l Socket with a pending connection.
void HubServer::accept_one(Listener& l)
{
    const int fd = ::accept4(l.fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
    {
        // Out of descriptors: the connection stays pending, so do not spin on it.
        if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return;
    }
    if (l.only_owner)
    {
        struct ucred cred;
        socklen_t len = sizeof(cred);
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || (cred.uid != l.owner && cred.uid != 0))
        {
            log_.error("istate", "refused a connection to " + l.name + ".sock from uid " + std::to_string(cred.uid) + " (pid " + std::to_string(cred.pid) + ")");
            ::close(fd);
            return;
        }
    }
    grpc::AddInsecureChannelFromFd(l.server.get(), fd); // takes ownership of fd
}

/// @brief Stop accepting, remove the sockets and cancel calls still open at @p deadline.
/// @param deadline When open streams are cancelled.
void HubServer::Shutdown(std::chrono::system_clock::time_point deadline)
{
    if (thread_.joinable())
    {
        const uint64_t one = 1;
        ssize_t n = ::write(wake_fd_, &one, sizeof(one));
        (void)n;
        thread_.join();
    }
    if (wake_fd_ >= 0)
    {
        ::close(wake_fd_);
        wake_fd_ = -1;
    }
    for (auto& l : listeners_)
    {
        if (l.fd < 0) continue;
        ::close(l.fd);
        ::unlink(l.path.c_str());
        l.fd = -1;
        l.server->Shutdown(deadline);
    }
}

/// @brief Wait until every server has stopped.
void HubServer::Wait()
{
    for (auto& l : listeners_) l.server->Wait();
}

} // namespace istate
} // namespace instr
