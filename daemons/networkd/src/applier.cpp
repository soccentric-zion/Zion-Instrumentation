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
 * @file daemons/networkd/src/applier.cpp
 * @brief Brings a settings document into force
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/networkd/applier.h"

#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>

#include "instr/common/crypto.h"

namespace instr
{
namespace networkd
{

using namespace settings;

namespace
{

using Clock = std::chrono::steady_clock;

/// @brief The image starts sshd per connection from this socket.
const char* const kSshUnit = "sshd.socket";
const char* const kChronyUnit = "chronyd.service";
const char* const kKeyDir = "/pst/state/networkd";

/// @brief An interface name as the instance of a unit, as `systemd-escape` writes it: `-` stands for `/` there.
std::string unit_instance(const std::string& name)
{
    std::string out;
    for (char c : name) out += c == '-' ? std::string("\\x2d") : std::string(1, c);
    return out;
}

/// @brief True when @p s starts with @p prefix and ends with @p suffix, with something between.
bool framed(const std::string& s, const std::string& prefix, const std::string& suffix)
{
    return s.size() > prefix.size() + suffix.size() && s.compare(0, prefix.size(), prefix) == 0 && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

/// @copydoc CommandRunner::run
CommandOutput ProcessRunner::run(const std::vector<std::string>& argv)
{
    CommandOutput out;
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0)
    {
        out.text = std::strerror(errno);
        return out;
    }
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    char path[] = "PATH=/usr/sbin:/usr/bin:/sbin:/bin";
    char locale[] = "LC_ALL=C";
    char* env[] = {path, locale, nullptr};

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 2);
    // The daemon ignores SIGPIPE; programs expect the default.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t dfl, none;
    sigemptyset(&none);
    sigemptyset(&dfl);
    sigaddset(&dfl, SIGPIPE);
    posix_spawnattr_setsigdefault(&attr, &dfl);
    posix_spawnattr_setsigmask(&attr, &none);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, args[0], &actions, &attr, args.data(), env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    ::close(fds[1]);
    if (rc != 0)
    {
        ::close(fds[0]);
        out.text = std::strerror(rc);
        return out;
    }

    const auto deadline = Clock::now() + std::chrono::duration<double>(timeout_s_);
    bool timed_out = false;
    for (;;)
    {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        struct pollfd p{fds[0], POLLIN, 0};
        const int n = left > 0 ? ::poll(&p, 1, int(left)) : 0;
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
        {
            timed_out = true;
            ::kill(pid, SIGKILL);
            break;
        }
        char buf[4096];
        const ssize_t got = ::read(fds[0], buf, sizeof(buf));
        if (got <= 0) break;
        if (out.text.size() < 4096) out.text.append(buf, size_t(got));
    }
    ::close(fds[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (timed_out)
    {
        out.rc = 124;
        out.text += "timed out";
        return out;
    }
    out.rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    while (!out.text.empty() && out.text.back() == '\n') out.text.pop_back();
    return out;
}

// ---------------- SystemApplier: files ----------------

/// @brief Contents of a file under the root; empty when it cannot be read.
std::string SystemApplier::read(const std::string& path) const
{
    std::ifstream f(root_ + path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// @brief Names in a directory under the root, sorted.
std::vector<std::string> SystemApplier::list(const std::string& dir) const
{
    std::vector<std::string> out;
    if (DIR* d = ::opendir((root_ + dir).c_str()))
    {
        while (const dirent* e = ::readdir(d))
            if (e->d_name[0] != '.') out.push_back(e->d_name);
        ::closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// @brief Replace a file in one step, with its final owner and mode from the start.
bool SystemApplier::write(const std::string& path, const File& f)
{
    const std::string full = root_ + path, tmp = full + ".tmp";
    auto fail = [&](const std::string& what) {
        errors_.push_back("cannot write " + path + ": " + what);
        ::unlink(tmp.c_str());
        return false;
    };
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return fail(std::strerror(errno));
    std::string problem;
    for (size_t off = 0; off < f.text.size() && problem.empty();)
    {
        const ssize_t n = ::write(fd, f.text.data() + off, f.text.size() - off);
        if (n < 0 && errno != EINTR) problem = std::strerror(errno);
        if (n > 0) off += size_t(n);
    }
    if (problem.empty() && f.access == Access::NetworkUser && root_.empty())
    {
        // systemd-networkd reads the key as its own user. The group comes from
        // the setgid directory or from membership; without either, say so.
        const struct group* g = ::getgrnam("systemd-network");
        struct stat st{};
        ::fstat(fd, &st);
        if (g && st.st_gid != g->gr_gid && ::fchown(fd, uid_t(-1), g->gr_gid) != 0) problem = std::string("cannot give it to group systemd-network: ") + std::strerror(errno);
    }
    const mode_t mode = f.access == Access::Public ? 0644 : f.access == Access::NetworkUser ? 0640 : 0600;
    if (problem.empty() && ::fchmod(fd, mode) != 0) problem = std::strerror(errno);
    if (::close(fd) != 0 && problem.empty()) problem = std::strerror(errno);
    if (!problem.empty()) return fail(problem);
    if (::rename(tmp.c_str(), full.c_str()) != 0) return fail(std::strerror(errno));
    return true;
}

/// @copydoc sync
std::vector<std::string> SystemApplier::sync(const std::string& dir, const std::string& prefix, const std::string& suffix, const Files& wanted)
{
    std::vector<std::string> changed;
    const std::vector<std::string> present = list(dir);
    for (const auto& name : present)
    {
        if (!framed(name, prefix, suffix) || wanted.count(dir + "/" + name)) continue;
        if (::unlink((root_ + dir + "/" + name).c_str()) != 0) errors_.push_back("cannot remove " + dir + "/" + name + ": " + std::strerror(errno));
        changed.push_back(name);
    }
    for (const auto& f : wanted)
    {
        if (f.first.compare(0, dir.size() + 1, dir + "/") != 0) continue;
        const std::string name = f.first.substr(dir.size() + 1);
        if (!framed(name, prefix, suffix)) continue;
        if (std::binary_search(present.begin(), present.end(), name) && read(f.first) == f.second.text) continue;
        struct stat st{};
        if (::stat((root_ + dir).c_str(), &st) != 0) ::mkdir((root_ + dir).c_str(), 0755);
        if (write(f.first, f.second)) changed.push_back(name);
    }
    return changed;
}

/// @brief Run a command and record a failure.
bool SystemApplier::command(const std::vector<std::string>& argv)
{
    const CommandOutput r = runner_.run(argv);
    if (r.rc == 0) return true;
    std::string line;
    for (const auto& a : argv) line += (line.empty() ? "" : " ") + a;
    errors_.push_back(line + " failed (" + std::to_string(r.rc) + "): " + r.text);
    return false;
}

/// @brief Call a D-Bus service that is started on demand; while it is not there yet, try again.
/// @param what What the call sets, for the message.
/// @param argv The busctl command.
void SystemApplier::call_service(const std::string& what, const std::vector<std::string>& argv)
{
    // Not in the list: refusals such as "Access denied" or "Invalid static hostname". Those stay.
    static const char* const not_there_yet[] = {"timed out", "Timed out", "Timeout", "timeout", "did not reply", "not reply", "Failed to connect", "not provided by any", "Could not activate", "Transport endpoint", "Connection reset", "disconnected", "start request repeated"};
    const auto deadline = Clock::now() + std::chrono::duration<double>(service_wait_s_);
    for (;;)
    {
        const CommandOutput r = runner_.run(argv);
        if (r.rc == 0) return;
        const bool again = r.rc == 124 || std::any_of(std::begin(not_there_yet), std::end(not_there_yet), [&](const char* s) { return r.text.find(s) != std::string::npos; });
        if (!again || Clock::now() >= deadline)
        {
            errors_.push_back(what + " could not be set: " + (r.text.empty() ? "error " + std::to_string(r.rc) : r.text));
            return;
        }
        std::this_thread::sleep_for(std::chrono::duration<double>(service_pause_s_));
    }
}

// ---------------- SystemApplier: parts ----------------

/// @brief Private key per tunnel, made on first use. A tunnel without one is dropped from @p s.
std::map<std::string, std::string> SystemApplier::load_wireguard_keys(Settings* s)
{
    std::map<std::string, std::string> keys;
    public_keys_.clear();
    std::vector<WgTunnel> usable;
    for (const auto& t : s->wireguard)
    {
        const std::string path = std::string(kKeyDir) + "/wireguard-" + t.name + ".key";
        std::string text = read(path);
        while (!text.empty() && text.back() == '\n') text.pop_back();
        crypto::X25519Key key;
        if (text.empty())
        {
            bool random_ok = true;
            key = crypto::x25519_generate([&](uint8_t* p, size_t n) { random_ok = random_ok && crypto::random_bytes(p, n).ok(); });
            text = crypto::base64_encode(std::string(reinterpret_cast<const char*>(key.priv.data()), key.priv.size()));
            if (!random_ok)
            {
                errors_.push_back("no randomness for the key of " + t.name);
                continue;
            }
            // Without a lasting key the peers would refuse this device after the next boot.
            if (!write(path, {text + "\n", Access::Private, ""})) continue;
        }
        auto raw = crypto::base64_decode(text);
        if (!raw.ok() || (*raw).size() != 32)
        {
            errors_.push_back(path + " is damaged");
            continue;
        }
        static const uint8_t base[32] = {9};
        const auto pub = crypto::x25519(reinterpret_cast<const uint8_t*>((*raw).data()), base);
        public_keys_[t.name] = crypto::base64_encode(std::string(reinterpret_cast<const char*>(pub.data()), pub.size()));
        keys[t.name] = text;
        usable.push_back(t);
    }
    s->wireguard = usable;
    return keys;
}

/// @brief Check the script, then load it in one transaction.
void SystemApplier::apply_firewall(const File& file)
{
    const std::string path = std::string(kZionNetDir) + "/nftables.nft";
    // After a restart of this daemon the file does not prove what the kernel holds.
    if (!unsure_ && read(path) == file.text) return;
    if (!write(path + ".new", file)) return;
    if (command({"nft", "-c", "-f", root_ + path + ".new"}) && command({"nft", "-f", root_ + path + ".new"}))
    {
        if (::rename((root_ + path + ".new").c_str(), (root_ + path).c_str()) != 0) errors_.push_back("cannot write " + path + ": " + std::strerror(errno));
        return;
    }
    ::unlink((root_ + path + ".new").c_str());
}

/// @brief True when the kernel has the interface.
bool SystemApplier::link_exists(const std::string& name) const
{
    struct stat st{};
    return ::stat((root_ + "/sys/class/net/" + name).c_str(), &st) == 0;
}

/// @brief Wait until the kernel has the interface.
bool SystemApplier::wait_for_link(const std::string& name) const
{
    const auto deadline = Clock::now() + std::chrono::duration<double>(link_wait_s_);
    while (!link_exists(name))
    {
        if (Clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return true;
}

/// @brief Interfaces, VLANs, bonds, bridges, tunnels, routes and DNS through systemd-networkd.
void SystemApplier::apply_network(const Settings& s, const Files& rendered)
{
    const std::string dir = kNetworkDir, etc = "/etc/systemd/network";
    std::map<std::string, std::string> image; // sorted by name, as systemd-networkd reads them
    for (const auto& name : list(etc))
        if (framed(name, "", ".network") || framed(name, "", ".netdev")) image[name] = read(etc + "/" + name);

    // Leave the image's file in charge where it says the same: taking over a
    // link makes systemd-networkd configure it again, which drops its lease.
    Files wanted = rendered;
    std::set<std::string> unwanted_links;
    for (const auto& i : managed_interfaces(s))
    {
        const std::string mine = dir + "/" + kFilePrefix + i.name;
        const std::string unit = wanted.at(mine + ".network").text;
        for (const auto& f : image)
        {
            if (!framed(f.first, "", ".network") || !unit_matches(f.second, i.name)) continue;
            if (same_unit(f.second, unit)) wanted.erase(mine + ".network");
            // The image put these VLANs on the link and the document does not.
            const auto keep = unit_values(unit, "Network", "VLAN");
            for (const auto& v : unit_values(f.second, "Network", "VLAN"))
                if (std::find(keep.begin(), keep.end(), v) == keep.end()) unwanted_links.insert(v);
            break;
        }
        auto netdev = wanted.find(mine + ".netdev");
        if (netdev == wanted.end()) continue;
        unwanted_links.erase(i.name);
        for (const auto& f : image)
            if (framed(f.first, "", ".netdev") && unit_values(f.second, "NetDev", "Name") == std::vector<std::string>{i.name} && same_unit(f.second, netdev->second.text))
            {
                wanted.erase(netdev);
                break;
            }
    }
    for (const auto& i : s.interfaces)
        if (rendered.count(dir + "/" + kFilePrefix + i.name + ".netdev")) unwanted_links.erase(i.name);

    // Known before the files change: which netdev files disappear or differ.
    std::set<std::string> stale_links = unwanted_links;
    std::vector<std::string> changed = sync(dir, kFilePrefix, ".netdev", wanted);
    for (const auto& name : changed)
    {
        const size_t p = std::strlen(kFilePrefix);
        stale_links.insert(name.substr(p, name.size() - p - std::strlen(".netdev")));
    }
    const std::vector<std::string> networks = sync(dir, kFilePrefix, ".network", wanted);
    changed.insert(changed.end(), networks.begin(), networks.end());

    // systemd-networkd never changes or removes an existing virtual interface.
    std::set<std::string> removed;
    for (const auto& name : stale_links)
        if (link_exists(name) && command({"ip", "link", "delete", "dev", name})) removed.insert(name);
    // Reading unchanged files again touches no link, so when in doubt do it.
    const bool any = std::any_of(wanted.begin(), wanted.end(), [&](const auto& f) { return f.first.compare(0, dir.size(), dir) == 0; });
    if (changed.empty() && removed.empty() && !(unsure_ && any)) return;
    if (!command({"networkctl", "reload"})) return;

    auto carriers = [&](const Interface& i) {
        std::vector<std::string> out = i.members;
        if (i.type == "vlan") out.push_back(i.vlan_parent);
        out.erase(std::remove_if(out.begin(), out.end(), [&](const std::string& n) { return !link_exists(n); }), out.end());
        return out;
    };
    std::set<std::string> again;
    for (const auto& i : s.interfaces)
    {
        if (!rendered.count(dir + "/" + kFilePrefix + i.name + ".netdev")) continue;
        const auto below = carriers(i);
        // A VLAN needs its parent; a parent that is not plugged in is no error.
        if (i.type == "vlan" && below.empty()) continue;
        if (removed.count(i.name) || !wait_for_link(i.name)) again.insert(below.begin(), below.end());
    }
    for (const auto& name : again) command({"networkctl", "reconfigure", name});
    for (const auto& f : rendered)
    {
        const std::string& name = f.second.netdev;
        if (name.empty()) continue;
        bool possible = true;
        for (const auto& i : s.interfaces)
            if (i.name == name && i.type == "vlan" && carriers(i).empty()) possible = false;
        if (possible && !wait_for_link(name)) errors_.push_back("systemd-networkd did not create " + name);
    }
}

/// @brief Wi-Fi client and access point.
void SystemApplier::apply_wifi(const Files& wanted)
{
    const std::pair<const char*, const char*> kinds[] = {{"wpa_supplicant-", "wpa_supplicant@"}, {"hostapd-", "hostapd@"}};
    std::vector<std::string> stop, restart, start;
    for (const auto& k : kinds)
    {
        const std::vector<std::string> changed = sync(kZionNetDir, k.first, ".conf", wanted);
        auto unit = [&](const std::string& file) {
            const size_t p = std::strlen(k.first);
            return k.second + unit_instance(file.substr(p, file.size() - p - std::strlen(".conf"))) + ".service";
        };
        for (const auto& name : changed) (wanted.count(std::string(kZionNetDir) + "/" + name) ? restart : stop).push_back(unit(name));
        if (!unsure_) continue;
        for (const auto& f : wanted)
        {
            const std::string name = f.first.substr(f.first.rfind('/') + 1);
            if (framed(name, k.first, ".conf") && std::find(changed.begin(), changed.end(), name) == changed.end()) start.push_back(unit(name));
        }
    }
    // --no-block: the unit waits for a radio that may not be plugged in.
    // Stop first, client and access point may swap the radio.
    for (const auto& u : stop) command({"systemctl", "--no-ask-password", "stop", u});
    for (const auto& u : restart) command({"systemctl", "--no-ask-password", "--no-block", "restart", u});
    for (const auto& u : start) command({"systemctl", "--no-ask-password", "--no-block", "start", u});
}

/// @brief SSH: files are read per connection, only the socket is switched.
void SystemApplier::apply_ssh(const Files& wanted, bool ssh_open)
{
    const size_t before = errors_.size();
    sync(std::string(kZionNetDir) + "/authorized_keys", "", "", wanted);
    // Never open SSH on keys that could not be written, a removed one may still be there.
    if (errors_.size() != before) ssh_open = false;
    const bool active = runner_.run({"systemctl", "is-active", "--quiet", kSshUnit}).rc == 0;
    if (active != ssh_open) command({"systemctl", "--no-ask-password", ssh_open ? "start" : "stop", kSshUnit});
}

/// @brief Time servers and time zone.
void SystemApplier::apply_time(const Settings& s, const Files& wanted)
{
    // The command socket of chronyd is for root, so `chronyc reload sources` is
    // left to the reload of its unit. A chronyd that is not running reads the file at its start.
    if (!sync(std::string(kZionNetDir) + "/chrony", "", ".sources", wanted).empty()) command({"systemctl", "--no-ask-password", "--no-block", "try-reload-or-restart", kChronyUnit});

    if (s.timezone.empty()) return;
    char buf[512];
    const ssize_t n = ::readlink((root_ + "/etc/localtime").c_str(), buf, sizeof(buf));
    std::string current = n > 0 ? std::string(buf, size_t(n)) : "UTC";
    const size_t at = current.rfind("zoneinfo/");
    if (at != std::string::npos) current = current.substr(at + std::strlen("zoneinfo/"));
    static const std::set<std::string> utc = {"UTC", "Universal", "Etc/UTC", "Etc/Universal", "Zulu", "Etc/Zulu"};
    if (current == s.timezone || (utc.count(current) && utc.count(s.timezone))) return;
    call_service("the time zone", {"busctl", "call", "org.freedesktop.timedate1", "/org/freedesktop/timedate1", "org.freedesktop.timedate1", "SetTimezone", "sb", s.timezone, "false"});
}

/// @brief Static host name.
void SystemApplier::apply_hostname(const Settings& s)
{
    if (s.hostname.empty()) return;
    char current[256] = {};
    ::gethostname(current, sizeof(current) - 1);
    if (s.hostname == current) return;
    call_service("the host name", {"busctl", "call", "org.freedesktop.hostname1", "/org/freedesktop/hostname1", "org.freedesktop.hostname1", "SetStaticHostname", "sb", s.hostname, "false"});
}

/// @copydoc IApplier::apply
std::vector<std::string> SystemApplier::apply(const Settings& document, bool ssh_open)
{
    errors_.clear();
    Settings s = document;
    const auto keys = load_wireguard_keys(&s);
    const Files files = render(s, ssh_open, keys);
    apply_firewall(files.at(std::string(kZionNetDir) + "/nftables.nft"));
    apply_network(s, files);
    apply_wifi(files);
    apply_ssh(files, ssh_open);
    apply_time(s, files);
    apply_hostname(s);
    unsure_ = !errors_.empty();
    return errors_;
}

} // namespace networkd
} // namespace instr
