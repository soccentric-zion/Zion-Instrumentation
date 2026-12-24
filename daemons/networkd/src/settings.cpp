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
 * @file daemons/networkd/src/settings.cpp
 * @brief Parsing, validation and rendering of the settings document
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include "instr/networkd/settings.h"

#include <arpa/inet.h>
#include <fnmatch.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <set>
#include <sstream>

#include "instr/common/crypto.h"
#include "instr/common/signature.h"

namespace instr
{
namespace networkd
{
namespace settings
{

namespace
{

// ---------------- reading ----------------

/// @brief String elements of a list member.
/// @param v Object holding the list, may be null.
/// @param key Member name.
/// @return The elements.
std::vector<std::string> strings(const JValue* v, const std::string& key)
{
    std::vector<std::string> out;
    const JValue* list = v ? v->find(key) : nullptr;
    if (list)
        for (const auto& i : list->items()) out.push_back(i.as_string());
    return out;
}

/// @brief Elements of a list member.
/// @param v Object holding the list, may be null.
/// @param key Member name.
/// @return The elements; empty when absent.
const std::vector<JValue>& items(const JValue* v, const std::string& key)
{
    static const std::vector<JValue> none;
    const JValue* list = v ? v->find(key) : nullptr;
    return list ? list->items() : none;
}

/// @brief Read an ipv4 or ipv6 section.
/// @param v Section, may be null.
/// @param dflt Method when none is given.
/// @return The settings.
IpSettings parse_ip_settings(const JValue* v, const std::string& dflt)
{
    IpSettings ip;
    ip.method = v ? v->get_string("method", dflt) : dflt;
    ip.addresses = strings(v, "addresses");
    ip.gateway = v ? v->get_string("gateway") : "";
    return ip;
}

/// @brief Read one entry of `interfaces`.
/// @param v Entry.
/// @return The interface.
Interface parse_interface(const JValue& v)
{
    Interface i;
    i.name = v.get_string("name");
    i.type = v.get_string("type", "ethernet");
    i.enabled = v.get_bool("enabled", true);
    i.ipv4 = parse_ip_settings(v.find("ipv4"), "dhcp");
    i.ipv6 = parse_ip_settings(v.find("ipv6"), "auto");
    i.metric = uint32_t(v.get_int("metric", 100));
    i.mtu = uint32_t(v.get_int("mtu", 0));
    i.mac_address = v.get_string("mac_address");
    if (const JValue* r = v.find("required_for_online")) i.required_for_online = r->as_bool();
    for (const auto& r : items(&v, "routes"))
    {
        Route route{r.get_string("destination"), r.get_string("gateway"), std::nullopt};
        if (const JValue* m = r.find("metric")) route.metric = uint32_t(m->as_number());
        i.routes.push_back(route);
    }
    if (const JValue* s = v.find("vlan"))
    {
        i.has_vlan = true;
        i.vlan_id = uint32_t(s->get_int("id"));
        i.vlan_parent = s->get_string("parent");
    }
    if (const JValue* s = v.find("bond"))
    {
        i.has_bond = true;
        i.bond_mode = s->get_string("mode", i.bond_mode);
        i.bond_primary = s->get_string("primary");
        i.members = strings(s, "members");
    }
    if (const JValue* s = v.find("bridge"))
    {
        i.has_bridge = true;
        i.stp = s->get_bool("stp", false);
        i.members = strings(s, "members");
    }
    return i;
}

// ---------------- addresses ----------------

/// @brief An IP address with prefix length.
struct Cidr
{
    int family = 0;                       ///< AF_INET or AF_INET6.
    std::array<uint8_t, 16> bytes{};      ///< Address, network order.
    unsigned prefix = 0;                  ///< Prefix length.
    /// @brief Bits in an address of this family.
    unsigned bits() const
    {
        return family == AF_INET ? 32 : 128;
    }
    /// @brief True when @p other lies in this network.
    /// @param other Address to test.
    bool contains(const Cidr& other) const
    {
        if (family != other.family) return false;
        for (unsigned b = 0; b < prefix; ++b)
        {
            const uint8_t mask = uint8_t(0x80u >> (b % 8));
            if ((bytes[b / 8] & mask) != (other.bytes[b / 8] & mask)) return false;
        }
        return true;
    }
    /// @brief True for an address a host can have.
    bool usable() const
    {
        if (std::all_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b == 0; })) return false;
        if (family == AF_INET) return bytes[0] < 224 && bytes[0] != 127;
        return bytes[0] != 0xff;
    }
    /// @brief True for an IPv6 link-local address.
    bool link_local() const
    {
        return family == AF_INET6 && bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80;
    }
};

/// @brief Parse a plain address.
/// @param s Text.
/// @return The address with a full-length prefix.
std::optional<Cidr> parse_ip(const std::string& s)
{
    for (int family : {AF_INET, AF_INET6})
    {
        Cidr c;
        c.family = family;
        c.prefix = c.bits();
        if (::inet_pton(family, s.c_str(), c.bytes.data()) == 1) return c;
    }
    return std::nullopt;
}

/// @brief Parse "address/prefix".
/// @param s Text.
/// @return The network.
std::optional<Cidr> parse_cidr(const std::string& s)
{
    const size_t slash = s.find('/');
    if (slash == std::string::npos) return std::nullopt;
    auto c = parse_ip(s.substr(0, slash));
    const std::string p = s.substr(slash + 1);
    if (!c || p.empty() || p.size() > 3 || p.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    c->prefix = unsigned(std::stoul(p));
    if (c->prefix > c->bits()) return std::nullopt;
    return c;
}

// ---------------- validation ----------------

/// @brief Collects problems while the document is checked.
struct Checker
{
    std::vector<Issue> issues;            ///< Found so far.
    std::map<std::string, std::string> addresses;   ///< Address → path of its first use.

    /// @brief Record a problem.
    void add(const std::string& path, const std::string& message)
    {
        issues.push_back({path, message});
    }

    /// @brief Check static addresses, their gateway and that no address is used twice.
    /// @param path Path of the object holding `addresses`.
    /// @param family Required family, 0 for any.
    /// @return The networks that are valid.
    std::vector<Cidr> check_addresses(const std::string& path, const std::vector<std::string>& list, int family)
    {
        std::vector<Cidr> nets;
        for (size_t n = 0; n < list.size(); ++n) check_address(path + "/" + std::to_string(n), list[n], family, &nets);
        return nets;
    }

    /// @brief Check one static address.
    void check_address(const std::string& path, const std::string& text, int family, std::vector<Cidr>* nets)
    {
        const char* what = family == AF_INET ? "an IPv4 address" : family == AF_INET6 ? "an IPv6 address" : "an IP address";
        auto c = parse_cidr(text);
        if (!c || (family && c->family != family)) return add(path, text + " is not " + what + " with prefix length");
        if (c->prefix == 0 || !c->usable()) return add(path, text + " cannot be the address of an interface");
        const std::string ip = text.substr(0, text.find('/'));
        auto seen = addresses.emplace(ip, path);
        if (!seen.second) return add(path, ip + " is already used at " + seen.first->second);
        nets->push_back(*c);
    }

    /// @brief Check the ipv4 or ipv6 section of an interface.
    void check_ip(const std::string& path, const IpSettings& ip, int family)
    {
        if (ip.method != "static")
        {
            if (!ip.addresses.empty()) add(path + "/addresses", "addresses need method static");
            if (!ip.gateway.empty()) add(path + "/gateway", "a gateway needs method static");
            return;
        }
        if (ip.addresses.empty()) add(path + "/addresses", "method static needs at least one address");
        auto nets = check_addresses(path + "/addresses", ip.addresses, family);
        if (ip.gateway.empty()) return;
        auto gw = parse_ip(ip.gateway);
        if (!gw || gw->family != family || !gw->usable()) return add(path + "/gateway", ip.gateway + (family == AF_INET ? " is not an IPv4 address" : " is not an IPv6 address"));
        if (nets.size() != ip.addresses.size() || gw->link_local()) return;
        if (std::none_of(nets.begin(), nets.end(), [&](const Cidr& n) { return n.contains(*gw); })) return add(path + "/gateway", ip.gateway + " is not in the subnet of any address");
        if (std::any_of(nets.begin(), nets.end(), [&](const Cidr& n) { return n.bytes == gw->bytes; })) add(path + "/gateway", ip.gateway + " is the address of the interface itself");
    }

    /// @brief Check a Wi-Fi secret.
    void check_psk(const std::string& path, const std::string& psk, bool open)
    {
        if (open)
        {
            if (!psk.empty()) add(path, "an open network has no passphrase");
            return;
        }
        if (psk == kRedacted) return add(path, "this is the placeholder for a hidden secret, not a passphrase");
        const bool hex = psk.size() == 64 && psk.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
        const bool printable = std::all_of(psk.begin(), psk.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; });
        if (!hex && (psk.size() < 8 || psk.size() > 63 || !printable)) add(path, "a passphrase has 8 to 63 printable ASCII characters, or 64 hexadecimal digits");
    }

    /// @brief Refuse control characters anywhere: every generated file is line based.
    void check_text(const std::string& path, const JValue& v)
    {
        if (v.is_string())
        {
            for (unsigned char c : v.as_string())
                if (c < 0x20 || c == 0x7f) return add(path, "control characters are not allowed");
        }
        for (const auto& m : v.members()) check_text(path + "/" + m.first, m.second);
        for (size_t i = 0; v.is_array() && i < v.items().size(); ++i) check_text(path + "/" + std::to_string(i), v.items()[i]);
    }

    void check_interfaces(const Settings& s);
    void check_wifi(const Settings& s);
    void check_wireguard(const Settings& s);
    void check_firewall(const Settings& s);
    void check_host(const Settings& s);
};

/// @brief Interfaces, their relations and routes.
void Checker::check_interfaces(const Settings& s)
{
    std::map<std::string, const Interface*> by_name;
    std::map<std::string, std::string> member_of;
    for (size_t n = 0; n < s.interfaces.size(); ++n)
    {
        const Interface& i = s.interfaces[n];
        const std::string path = "/interfaces/" + std::to_string(n);
        if (i.name == "lo" || i.name == "all" || i.name == "default") add(path + "/name", i.name + " is reserved");
        if (!by_name.emplace(i.name, &i).second) add(path + "/name", i.name + " is listed twice");
    }
    for (size_t n = 0; n < s.interfaces.size(); ++n)
    {
        const Interface& i = s.interfaces[n];
        const std::string path = "/interfaces/" + std::to_string(n);
        const std::pair<const char*, bool> sections[] = {{"vlan", i.has_vlan}, {"bond", i.has_bond}, {"bridge", i.has_bridge}};
        for (const auto& sec : sections)
        {
            if (sec.second && i.type != sec.first) add(path + "/" + sec.first, std::string("only allowed with type ") + sec.first);
            if (!sec.second && i.type == sec.first) add(path + "/" + sec.first, std::string("required with type ") + sec.first);
        }
        check_ip(path + "/ipv4", i.ipv4, AF_INET);
        check_ip(path + "/ipv6", i.ipv6, AF_INET6);
        if (!i.mac_address.empty() && (std::stoul(i.mac_address.substr(0, 2), nullptr, 16) & 1)) add(path + "/mac_address", "a multicast address cannot be the address of an interface");
        for (size_t r = 0; r < i.routes.size(); ++r)
        {
            const Route& route = i.routes[r];
            const std::string rp = path + "/routes/" + std::to_string(r);
            auto gw = parse_ip(route.gateway);
            if (!route.gateway.empty() && !gw) add(rp + "/gateway", route.gateway + " is not an IP address");
            if (route.destination == "default")
            {
                if (route.gateway.empty()) add(rp + "/gateway", "a default route needs a gateway");
                continue;
            }
            auto dst = parse_cidr(route.destination);
            if (!dst)
                add(rp + "/destination", route.destination + " is not a network in CIDR form");
            else if (gw && gw->family != dst->family)
                add(rp + "/gateway", "gateway and destination belong to different IP versions");
        }
        if (i.type == "vlan" && i.has_vlan)
        {
            auto parent = by_name.find(i.vlan_parent);
            if (i.vlan_parent == i.name) { add(path + "/vlan/parent", "an interface cannot be its own parent"); }
            else if (parent != by_name.end() && parent->second->type == "vlan") { add(path + "/vlan/parent", i.vlan_parent + " is a VLAN itself"); }
            for (size_t o = 0; o < n; ++o)
                if (s.interfaces[o].type == "vlan" && s.interfaces[o].vlan_parent == i.vlan_parent && s.interfaces[o].vlan_id == i.vlan_id) add(path + "/vlan/id", "VLAN " + std::to_string(i.vlan_id) + " on " + i.vlan_parent + " is already " + s.interfaces[o].name);
        }
        if (i.type != "bond" && i.type != "bridge") continue;
        const std::string mp = path + "/" + i.type + "/members";
        if (i.type == "bond" && i.members.empty()) add(mp, "a bond needs at least one member");
        if (!i.bond_primary.empty())
        {
            if (i.bond_mode != "active-backup") add(path + "/bond/primary", "only allowed with mode active-backup");
            if (std::find(i.members.begin(), i.members.end(), i.bond_primary) == i.members.end()) add(path + "/bond/primary", i.bond_primary + " is not a member");
        }
        for (size_t k = 0; k < i.members.size(); ++k)
        {
            const std::string& m = i.members[k];
            const std::string p = mp + "/" + std::to_string(k);
            if (m == i.name) add(p, "an interface cannot be its own member");
            auto other = member_of.emplace(m, i.name);
            if (!other.second) add(p, m + " is already a member of " + other.first->second);
            auto entry = by_name.find(m);
            if (entry == by_name.end()) continue;
            const Interface& e = *entry->second;
            const bool type_ok = e.type == "ethernet" || (i.type == "bridge" && (e.type == "vlan" || e.type == "bond"));
            if (!type_ok) add(p, "a " + e.type + " interface cannot be a member of a " + i.type);
            if (e.ipv4.method != "disabled" || e.ipv6.method != "disabled" || !e.routes.empty()) add(p, m + " is a member of " + i.name + " and cannot have IP settings of its own; set both methods to disabled");
        }
    }
}

/// @brief Wi-Fi client and access point.
void Checker::check_wifi(const Settings& s)
{
    const WifiClient& c = s.wifi_client;
    const AccessPoint& a = s.access_point;
    if ((c.enabled || a.enabled) && s.wifi_country.empty()) add("/wifi/country", "a two letter country code is needed when Wi-Fi is on");
    std::set<std::string> ssids;
    for (size_t n = 0; n < c.networks.size(); ++n)
    {
        const std::string p = "/wifi/client/networks/" + std::to_string(n);
        if (!ssids.insert(c.networks[n].ssid).second) add(p + "/ssid", "this network is listed twice");
        check_psk(p + "/psk", c.networks[n].psk, c.networks[n].security == "open");
    }
    for (const auto& i : s.interfaces)
        if (c.enabled && i.name == c.interface && i.type != "wifi") add("/wifi/client/interface", i.name + " is listed as " + i.type);
    if (!a.enabled) return;
    const std::string p = "/wifi/access_point";
    if (c.enabled && a.interface == c.interface) add(p + "/interface", "the client already uses " + a.interface);
    if (a.ssid.empty()) add(p + "/ssid", "required when the access point is on");
    check_psk(p + "/psk", a.psk, a.security == "open");
    static const std::set<uint32_t> five = {36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
    if (a.band == "5GHz" ? !five.count(a.channel) : a.channel > 13) add(p + "/channel", std::to_string(a.channel) + " is not a " + a.band + " channel");
    std::vector<Cidr> nets;
    check_address(p + "/address", a.address, AF_INET, &nets);
    if (a.dhcp_server && !nets.empty() && nets[0].prefix > 29) add(p + "/address", "the DHCP server needs a prefix length of 29 or less");
    for (const auto& i : s.interfaces)
    {
        if (i.name == a.interface && i.type != "wifi") add(p + "/interface", i.name + " is listed as " + i.type);
        if (std::find(i.members.begin(), i.members.end(), a.interface) != i.members.end()) add(p + "/interface", a.interface + " is a member of " + i.name);
    }
}

/// @brief WireGuard tunnels.
void Checker::check_wireguard(const Settings& s)
{
    std::set<std::string> names;
    std::set<uint32_t> ports;
    for (const auto& i : s.interfaces) names.insert(i.name);
    for (size_t n = 0; n < s.wireguard.size(); ++n)
    {
        const WgTunnel& t = s.wireguard[n];
        const std::string path = "/wireguard/" + std::to_string(n);
        if (!names.insert(t.name).second || t.name == "lo") add(path + "/name", t.name + " is already used by another interface");
        if (t.listen_port && !ports.insert(t.listen_port).second) add(path + "/listen_port", "another tunnel uses this port");
        if (t.addresses.empty()) add(path + "/addresses", "a tunnel needs an address");
        check_addresses(path + "/addresses", t.addresses, 0);
        std::set<std::string> keys;
        for (size_t k = 0; k < t.peers.size(); ++k)
        {
            const WgPeer& peer = t.peers[k];
            const std::string pp = path + "/peers/" + std::to_string(k);
            if (!keys.insert(peer.public_key).second) add(pp + "/public_key", "this peer is listed twice");
            if (!peer.endpoint.empty())
            {
                const size_t colon = peer.endpoint.rfind(':');
                const unsigned long port = std::stoul(peer.endpoint.substr(colon + 1));
                const std::string host = peer.endpoint.substr(0, colon);
                if (port == 0 || port > 65535) add(pp + "/endpoint", "port out of range");
                if (host.front() == '[' && !parse_ip(host.substr(1, host.size() - 2))) add(pp + "/endpoint", host + " is not an IPv6 address");
            }
            for (size_t a = 0; a < peer.allowed_ips.size(); ++a)
            {
                auto net = parse_cidr(peer.allowed_ips[a]);
                const std::string ap = pp + "/allowed_ips/" + std::to_string(a);
                if (!net)
                    add(ap, peer.allowed_ips[a] + " is not a network in CIDR form");
                else if (net->prefix == 0)
                    add(ap, "a tunnel cannot take over the default route");
            }
        }
    }
}

/// @brief Port ranges of a rule.
/// @param text "502" or "5000-5010,8883", already matching the schema.
/// @return First and last port of each range.
std::vector<std::pair<unsigned long, unsigned long>> port_ranges(const std::string& text)
{
    std::vector<std::pair<unsigned long, unsigned long>> out;
    std::istringstream in(text);
    for (std::string part; std::getline(in, part, ',');)
    {
        const size_t dash = part.find('-');
        const unsigned long lo = std::stoul(part);
        out.emplace_back(lo, dash == std::string::npos ? lo : std::stoul(part.substr(dash + 1)));
    }
    return out;
}

/// @brief Firewall rules and NAT.
void Checker::check_firewall(const Settings& s)
{
    for (size_t n = 0; n < s.rules.size(); ++n)
    {
        const FirewallRule& r = s.rules[n];
        const std::string path = "/firewall/rules/" + std::to_string(n);
        if (!r.source.empty() && !parse_cidr(r.source) && !parse_ip(r.source)) add(path + "/source", r.source + " is not an address or network");
        if (r.ports.empty()) continue;
        if (r.protocol == "any") add(path + "/ports", "ports need protocol tcp or udp");
        auto ranges = port_ranges(r.ports);
        std::sort(ranges.begin(), ranges.end());
        for (size_t k = 0; k < ranges.size(); ++k)
        {
            if (ranges[k].first == 0 || ranges[k].second > 65535 || ranges[k].first > ranges[k].second) add(path + "/ports", r.ports + " has a port or range out of order or out of bounds");
            if (k && ranges[k].first <= ranges[k - 1].second) add(path + "/ports", r.ports + " names a port twice");
        }
    }
    std::set<std::string> used;
    for (size_t n = 0; n < s.port_forwards.size(); ++n)
    {
        const PortForward& f = s.port_forwards[n];
        const std::string path = "/firewall/port_forwards/" + std::to_string(n);
        if (f.protocol == "tcp" && (f.listen_port == 80 || f.listen_port == 8443)) add(path + "/listen_port", "this port belongs to the web page of the device");
        auto dst = parse_ip(f.destination);
        if (!dst || dst->family != AF_INET || !dst->usable()) add(path + "/destination", f.destination + " is not a usable IPv4 address");
        if (!used.insert(f.protocol + std::to_string(f.listen_port) + "@" + f.interface).second) add(path + "/listen_port", "this port is already forwarded");
    }
}

/// @brief Host name, SSH and DNS.
void Checker::check_host(const Settings& s)
{
    for (size_t n = 0; n < s.dns_servers.size(); ++n)
        if (!parse_ip(s.dns_servers[n])) add("/dns/servers/" + std::to_string(n), s.dns_servers[n] + " is not an IP address");
    static const std::set<std::string> types = {"ssh-ed25519", "ssh-rsa", "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521", "sk-ssh-ed25519@openssh.com", "sk-ecdsa-sha2-nistp256@openssh.com"};
    std::set<std::string> users;
    size_t total = 0;
    for (size_t n = 0; n < s.authorized_keys.size(); ++n)
    {
        const UserKeys& u = s.authorized_keys[n];
        const std::string path = "/ssh/authorized_keys/" + std::to_string(n);
        if (u.user == "root") add(path + "/user", "root cannot log in over SSH");
        if (!users.insert(u.user).second) add(path + "/user", u.user + " is listed twice");
        total += u.keys.size();
        for (size_t k = 0; k < u.keys.size(); ++k)
        {
            const std::string kp = path + "/keys/" + std::to_string(k);
            std::istringstream in(u.keys[k]);
            std::string type, blob;
            in >> type >> blob;
            if (u.keys[k].find("PRIVATE KEY") != std::string::npos)
            {
                add(kp, "this is a private key; only public keys belong here");
                continue;
            }
            if (!types.count(type) || u.keys[k].compare(0, type.size(), type) != 0)
            {
                add(kp, "not an OpenSSH public key of a supported type");
                continue;
            }
            // The blob repeats the type as its first length-prefixed field.
            auto raw = crypto::base64_decode(blob);
            const std::string head = std::string(3, '\0') + char(type.size()) + type;
            if (!raw.ok() || (*raw).size() <= head.size() || (*raw).compare(0, head.size(), head) != 0) add(kp, "the key data is damaged or incomplete");
        }
    }
    if (s.ssh_enabled && total == 0) add("/ssh/authorized_keys", "SSH needs at least one key, passwords are refused");
}

} // namespace

/// @copydoc parse
Settings parse(const JValue& doc)
{
    Settings s;
    s.hostname = doc.get_string("hostname");
    s.timezone = doc.get_string("timezone");
    s.ntp_servers = strings(doc.find("ntp"), "servers");
    if (const JValue* ssh = doc.find("ssh"))
    {
        s.ssh_enabled = ssh->get_bool("enabled", false);
        for (const auto& u : items(ssh, "authorized_keys")) s.authorized_keys.push_back({u.get_string("user"), strings(&u, "keys")});
    }
    if (const JValue* dns = doc.find("dns"))
    {
        s.dns_servers = strings(dns, "servers");
        s.dns_search = strings(dns, "search");
        s.dns_override = dns->get_bool("override_dhcp", false);
    }
    for (const auto& i : items(&doc, "interfaces")) s.interfaces.push_back(parse_interface(i));
    if (const JValue* wifi = doc.find("wifi"))
    {
        s.wifi_country = wifi->get_string("country");
        if (const JValue* c = wifi->find("client"))
        {
            s.wifi_client.enabled = c->get_bool("enabled", false);
            s.wifi_client.interface = c->get_string("interface", "wlan0");
            for (const auto& n : items(c, "networks")) s.wifi_client.networks.push_back({n.get_string("ssid"), n.get_string("security", "wpa"), n.get_string("psk"), n.get_bool("hidden", false), int(n.get_int("priority", 0))});
        }
        if (const JValue* a = wifi->find("access_point"))
        {
            AccessPoint& ap = s.access_point;
            ap.enabled = a->get_bool("enabled", false);
            ap.interface = a->get_string("interface", "wlan0");
            ap.ssid = a->get_string("ssid");
            ap.security = a->get_string("security", "wpa2");
            ap.psk = a->get_string("psk");
            ap.hidden = a->get_bool("hidden", false);
            ap.band = a->get_string("band", "2.4GHz");
            ap.channel = uint32_t(a->get_int("channel", ap.band == "5GHz" ? 36 : 6));
            ap.address = a->get_string("address", ap.address);
            ap.dhcp_server = a->get_bool("dhcp_server", true);
            ap.share_uplink = a->get_bool("share_uplink", false);
        }
    }
    for (const auto& t : items(&doc, "wireguard"))
    {
        WgTunnel w;
        w.name = t.get_string("name");
        w.enabled = t.get_bool("enabled", true);
        w.addresses = strings(&t, "addresses");
        w.listen_port = uint32_t(t.get_int("listen_port", 0));
        w.mtu = uint32_t(t.get_int("mtu", 0));
        for (const auto& p : items(&t, "peers")) w.peers.push_back({p.get_string("public_key"), p.get_string("preshared_key"), p.get_string("endpoint"), strings(&p, "allowed_ips"), uint32_t(p.get_int("keepalive_s", 0))});
        s.wireguard.push_back(w);
    }
    if (const JValue* fw = doc.find("firewall"))
    {
        s.firewall_enabled = fw->get_bool("enabled", true);
        for (const auto& r : items(fw, "rules")) s.rules.push_back({r.get_string("action"), r.get_string("protocol", "any"), r.get_string("ports"), r.get_string("source"), r.get_string("interface")});
        s.masquerade = strings(fw, "masquerade");
        for (const auto& f : items(fw, "port_forwards")) s.port_forwards.push_back({f.get_string("protocol"), uint32_t(f.get_int("listen_port")), f.get_string("interface"), f.get_string("destination"), uint32_t(f.get_int("destination_port"))});
    }
    return s;
}

/// @copydoc validate
std::vector<Issue> validate(const JValue& doc)
{
    const Settings s = parse(doc);
    Checker c;
    c.check_text("", doc);
    c.check_interfaces(s);
    c.check_wifi(s);
    c.check_wireguard(s);
    c.check_firewall(s);
    c.check_host(s);
    return c.issues;
}

/// @copydoc can_cut_connectivity
bool can_cut_connectivity(const JValue& before, const JValue& after)
{
    // Compare what would be generated, not the text: spelling out a default is
    // no change. SSH is left out on purpose, as it is final at once.
    auto view = [](const JValue& doc) {
        std::map<std::string, std::string> keys;
        const Settings s = parse(doc);
        for (const auto& t : s.wireguard) keys[t.name] = "";
        std::string text;
        for (const auto& f : render(s, false, keys))
            if (f.first.rfind(std::string(kZionNetDir) + "/ssh", 0) && f.first.rfind(std::string(kZionNetDir) + "/chrony", 0) && f.first.rfind(std::string(kZionNetDir) + "/authorized_keys", 0)) text += f.first + "\n" + f.second.text;
        return text;
    };
    return view(before) != view(after);
}

/// @copydoc redact
JValue redact(const JValue& doc)
{
    if (doc.is_array())
    {
        JValue out = JValue::array();
        for (const auto& i : doc.items()) out.push(redact(i));
        return out;
    }
    if (!doc.is_object()) return doc;
    JValue out = JValue::object();
    for (const auto& m : doc.members())
    {
        const bool secret = (m.first == "psk" || m.first == "preshared_key") && m.second.is_string() && !m.second.as_string().empty();
        out.set(m.first, secret ? JValue(std::string(kRedacted)) : redact(m.second));
    }
    return out;
}

// ---------------- rendering ----------------

namespace
{

/// @brief First line of every generated file.
const char* const kHeader = "# Generated by networkd from its settings document. Changes are overwritten.\n";

/// @brief True when the device routes for others.
/// @param s Settings.
bool forwards_traffic(const Settings& s)
{
    return !s.masquerade.empty() || !s.port_forwards.empty() || (s.access_point.enabled && s.access_point.share_uplink);
}

/// @brief The .network file of an interface.
/// @param s Settings.
/// @param i Interface.
/// @return File text.
std::string network_unit(const Settings& s, const Interface& i)
{
    std::string master;
    for (const auto& m : s.interfaces)
    {
        if (std::find(m.members.begin(), m.members.end(), i.name) == m.members.end()) continue;
        master = (m.type == "bond" ? "Bond=" : "Bridge=") + m.name + "\n";
        if (m.bond_primary == i.name) master += "PrimarySlave=yes\n";
    }
    std::ostringstream o;
    o << kHeader << "[Match]\nName=" << i.name << "\n\n[Link]\n";
    if (!i.mac_address.empty()) o << "MACAddress=" << i.mac_address << "\n";
    if (i.mtu) o << "MTUBytes=" << i.mtu << "\n";
    if (!i.enabled) o << "ActivationPolicy=always-down\n";
    if (!i.enabled || !i.required_for_online.value_or(i.type == "ethernet")) o << "RequiredForOnline=no\n";

    o << "\n[Network]\n";
    if (!master.empty())
    {
        o << master << "LinkLocalAddressing=no\nIPv6AcceptRA=no\n";
        return o.str();
    }
    const bool dhcp4 = i.enabled && i.ipv4.method == "dhcp";
    const bool auto6 = i.enabled && i.ipv6.method == "auto";
    o << "DHCP=" << (dhcp4 ? (auto6 ? "yes" : "ipv4") : (auto6 ? "ipv6" : "no")) << "\n";
    o << "IPv6AcceptRA=" << (auto6 ? "yes" : "no") << "\n";
    if (i.ipv6.method == "disabled") o << "LinkLocalAddressing=no\n";
    for (const auto& v : s.interfaces)
        if (v.type == "vlan" && v.vlan_parent == i.name) o << "VLAN=" << v.name << "\n";
    const bool configured = i.ipv4.method != "disabled" || i.ipv6.method != "disabled";
    if (configured)
    {
        for (const auto& d : s.dns_servers) o << "DNS=" << d << "\n";
        for (const auto& d : s.dns_search) o << "Domains=" << d << "\n";
    }
    if (forwards_traffic(s)) o << "IPForward=ipv4\n";
    for (const IpSettings* ip : {&i.ipv4, &i.ipv6})
    {
        if (ip->method != "static") continue;
        for (const auto& a : ip->addresses) o << "\n[Address]\nAddress=" << a << "\n";
        if (!ip->gateway.empty()) o << "\n[Route]\nGateway=" << ip->gateway << "\nMetric=" << i.metric << "\n";
    }
    for (const auto& r : i.routes)
    {
        o << "\n[Route]\n";
        if (r.destination != "default") o << "Destination=" << r.destination << "\n";
        if (!r.gateway.empty()) o << "Gateway=" << r.gateway << "\n";
        if (r.metric) o << "Metric=" << *r.metric << "\n";
    }
    if (dhcp4)
    {
        o << "\n[DHCPv4]\nRouteMetric=" << i.metric << "\n";
        if (s.dns_override) o << "UseDNS=no\n";
    }
    if (auto6 && s.dns_override) o << "\n[DHCPv6]\nUseDNS=no\n\n[IPv6AcceptRA]\nUseDNS=no\n";
    return o.str();
}

/// @brief The .netdev file of a VLAN, bond or bridge.
/// @param i Interface.
/// @return File text.
std::string netdev_unit(const Interface& i)
{
    std::ostringstream o;
    o << kHeader << "[NetDev]\nName=" << i.name << "\nKind=" << i.type << "\n";
    if (i.type == "vlan") o << "\n[VLAN]\nId=" << i.vlan_id << "\n";
    if (i.type == "bond") o << "\n[Bond]\nMode=" << i.bond_mode << "\nMIIMonitorSec=100ms\n";
    if (i.type == "bridge") o << "\n[Bridge]\nSTP=" << (i.stp ? "yes" : "no") << "\n";
    return o.str();
}

/// @brief The .netdev file of a tunnel.
/// @param t Tunnel.
/// @param private_key Base64 private key.
/// @return File text.
std::string wireguard_unit(const WgTunnel& t, const std::string& private_key)
{
    std::ostringstream o;
    o << kHeader << "[NetDev]\nName=" << t.name << "\nKind=wireguard\n";
    if (t.mtu) o << "MTUBytes=" << t.mtu << "\n";
    o << "\n[WireGuard]\nPrivateKey=" << private_key << "\nRouteTable=main\n";
    if (t.listen_port) o << "ListenPort=" << t.listen_port << "\n";
    for (const auto& p : t.peers)
    {
        o << "\n[WireGuardPeer]\nPublicKey=" << p.public_key << "\n";
        if (!p.preshared_key.empty()) o << "PresharedKey=" << p.preshared_key << "\n";
        if (!p.endpoint.empty()) o << "Endpoint=" << p.endpoint << "\n";
        for (const auto& a : p.allowed_ips) o << "AllowedIPs=" << a << "\n";
        if (p.keepalive_s) o << "PersistentKeepalive=" << p.keepalive_s << "\n";
    }
    return o.str();
}

/// @brief wpa_supplicant configuration. SSIDs are hex, so no byte in them can end the value.
/// @param s Settings.
/// @return File text.
std::string wpa_supplicant_conf(const Settings& s)
{
    std::ostringstream o;
    o << kHeader << "ctrl_interface=/run/wpa_supplicant\ncountry=" << s.wifi_country << "\n";
    for (const auto& n : s.wifi_client.networks)
    {
        o << "\nnetwork={\n\tssid=" << crypto::hex_encode(n.ssid) << "\n";
        if (n.hidden) o << "\tscan_ssid=1\n";
        if (n.security == "open") { o << "\tkey_mgmt=NONE\n"; }
        else if (n.psk.size() == 64) { o << "\tkey_mgmt=WPA-PSK WPA-PSK-SHA256\n\tpsk=" << n.psk << "\n"; }
        else if (n.psk.find('"') != std::string::npos)
        {
            // wpa_supplicant cannot read a quote in `psk`, so give it the derived key, and for SAE the passphrase in hex.
            auto key = crypto::wpa_psk(n.ssid, n.psk);
            o << "\tkey_mgmt=" << (key.ok() ? "WPA-PSK WPA-PSK-SHA256 " : "") << "SAE\n\tieee80211w=1\n";
            if (key.ok()) o << "\tpsk=" << *key << "\n";
            o << "\tsae_password=" << crypto::hex_encode(n.psk) << "\n";
        }
        else { o << "\tkey_mgmt=WPA-PSK WPA-PSK-SHA256 SAE\n\tieee80211w=1\n\tpsk=\"" << n.psk << "\"\n"; }
        if (n.priority) o << "\tpriority=" << n.priority << "\n";
        o << "}\n";
    }
    return o.str();
}

/// @brief hostapd configuration.
/// @param s Settings.
/// @return File text.
std::string hostapd_conf(const Settings& s)
{
    const AccessPoint& a = s.access_point;
    const bool five = a.band == "5GHz";
    std::ostringstream o;
    o << kHeader << "interface=" << a.interface << "\ndriver=nl80211\nctrl_interface=/run/hostapd\n";
    o << "country_code=" << s.wifi_country << "\nieee80211d=1\n";
    o << "ssid2=" << crypto::hex_encode(a.ssid) << "\nignore_broadcast_ssid=" << (a.hidden ? 1 : 0) << "\n";
    o << "hw_mode=" << (five ? "a" : "g") << "\nchannel=" << a.channel << "\nieee80211n=1\nwmm_enabled=1\n";
    if (five) o << "ieee80211ac=1\n";
    o << "auth_algs=1\n";
    if (a.security != "open") o << "wpa=2\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\n" << (a.psk.size() == 64 ? "wpa_psk=" : "wpa_passphrase=") << a.psk << "\n";
    return o.str();
}

/// @brief The .network file of the access point.
/// @param s Settings.
/// @return File text.
std::string access_point_unit(const Settings& s)
{
    const AccessPoint& a = s.access_point;
    std::string text = std::string(kHeader) + "[Match]\nName=" + a.interface + "\n\n[Link]\nRequiredForOnline=no\n\n[Network]\nDHCP=no\nIPv6AcceptRA=no\n";
    if (a.dhcp_server) text += "DHCPServer=yes\n";
    if (forwards_traffic(s)) text += "IPForward=ipv4\n";
    return text + "\n[Address]\nAddress=" + a.address + "\n";
}

} // namespace

/// @copydoc managed_interfaces
std::vector<Interface> managed_interfaces(const Settings& s)
{
    std::vector<Interface> out;
    std::set<std::string> names;
    for (const auto& i : s.interfaces)
    {
        // The access point has a file of its own.
        if (s.access_point.enabled && i.name == s.access_point.interface) continue;
        out.push_back(i);
        names.insert(i.name);
    }
    for (const auto& i : s.interfaces)
    {
        std::vector<std::string> named = i.members;
        if (i.type == "vlan") named.push_back(i.vlan_parent);
        for (const auto& n : named)
        {
            if (!names.insert(n).second) continue;
            Interface extra; // the defaults are those of the image: DHCP
            extra.name = n;
            out.push_back(extra);
        }
    }
    return out;
}

/// @copydoc render_nftables
std::string render_nftables(const Settings& s, bool ssh_open)
{
    std::ostringstream o;
    const std::string table = std::string("table inet ") + kNftTable;
    // Declare, delete, build: the empty declaration keeps the delete from
    // failing when the table is new. Never `flush ruleset`, which would drop
    // the tables of others.
    o << kHeader << table << " { }\ndelete " << table << "\n";
    const bool share = s.access_point.enabled && s.access_point.share_uplink;
    const bool nat = !s.masquerade.empty() || !s.port_forwards.empty() || share;
    if (!s.firewall_enabled && !nat) return o.str();
    o << table << " {\n";
    if (s.firewall_enabled)
    {
        o << "  chain input {\n    type filter hook input priority filter; policy drop;\n";
        o << "    iifname \"lo\" accept\n    ct state established,related accept\n    ct state invalid drop\n";
        // Protocols by number: nft looks names up in /etc/protocols, which an
        // image may not have. 1 is ICMP, 58 ICMPv6.
        o << "    meta l4proto { 1, 58 } accept\n";
        o << "    udp sport 67 udp dport 68 accept\n    udp sport 547 udp dport 546 accept\n";
        o << "    tcp dport { 80, 8443 } accept\n";
        for (const auto& t : s.wireguard)
            if (t.enabled && t.listen_port) o << "    udp dport " << t.listen_port << " accept\n";
        if (s.access_point.enabled && s.access_point.dhcp_server) o << "    iifname \"" << s.access_point.interface << "\" udp dport 67 accept\n";
        for (const auto& r : s.rules)
        {
            o << "    ";
            if (!r.interface.empty()) o << "iifname \"" << r.interface << "\" ";
            if (!r.source.empty()) o << (r.source.find(':') == std::string::npos ? "ip" : "ip6") << " saddr " << r.source << " ";
            if (!r.ports.empty())
                o << r.protocol << " dport { " << r.ports << " } ";
            else if (r.protocol != "any")
                o << "meta l4proto " << (r.protocol == "tcp" ? 6 : 17) << " ";
            o << (r.action == "allow" ? "accept" : "drop") << "\n";
        }
        if (ssh_open) o << "    tcp dport 22 accept\n";
        o << "  }\n";
        o << "  chain forward {\n    type filter hook forward priority filter; policy drop;\n    ct state established,related accept\n";
        if (!s.port_forwards.empty()) o << "    ct status dnat accept\n";
        for (const auto& m : s.masquerade) o << "    oifname \"" << m << "\" accept\n";
        if (share) o << "    iifname \"" << s.access_point.interface << "\" accept\n";
        o << "  }\n";
    }
    if (!s.port_forwards.empty())
    {
        o << "  chain prerouting {\n    type nat hook prerouting priority dstnat;\n";
        for (const auto& f : s.port_forwards)
        {
            o << "    ";
            if (!f.interface.empty()) { o << "iifname \"" << f.interface << "\" "; }
            // What clients of the access point send elsewhere is not ours to redirect.
            else if (share) { o << "iifname != \"" << s.access_point.interface << "\" "; }
            o << f.protocol << " dport " << f.listen_port << " dnat ip to " << f.destination << ":" << f.destination_port << "\n";
        }
        o << "  }\n";
    }
    if (!s.masquerade.empty() || share)
    {
        o << "  chain postrouting {\n    type nat hook postrouting priority srcnat;\n";
        for (const auto& m : s.masquerade) o << "    oifname \"" << m << "\" masquerade\n";
        if (share) o << "    iifname \"" << s.access_point.interface << "\" oifname != \"" << s.access_point.interface << "\" masquerade\n";
        o << "  }\n";
    }
    o << "}\n";
    return o.str();
}

/// @copydoc render
std::map<std::string, File> render(const Settings& s, bool ssh_open, const std::map<std::string, std::string>& wg_private_keys)
{
    std::map<std::string, File> out;
    const std::string net = std::string(kNetworkDir) + "/" + kFilePrefix;
    const std::string dir = std::string(kZionNetDir) + "/";
    for (const auto& i : managed_interfaces(s))
    {
        out[net + i.name + ".network"] = {network_unit(s, i), Access::Public, ""};
        if (i.type == "vlan" || i.type == "bond" || i.type == "bridge") out[net + i.name + ".netdev"] = {netdev_unit(i), Access::Public, i.name};
    }
    for (const auto& t : s.wireguard)
    {
        if (!t.enabled) continue;
        auto key = wg_private_keys.find(t.name);
        out[net + t.name + ".netdev"] = {wireguard_unit(t, key == wg_private_keys.end() ? "" : key->second), Access::NetworkUser, t.name};
        std::string unit = std::string(kHeader) + "[Match]\nName=" + t.name + "\n\n[Link]\nRequiredForOnline=no\n\n[Network]\nDHCP=no\nIPv6AcceptRA=no\n";
        for (const auto& a : t.addresses) unit += "\n[Address]\nAddress=" + a + "\n";
        out[net + t.name + ".network"] = {unit, Access::Public, ""};
    }
    if (s.wifi_client.enabled) out[dir + "wpa_supplicant-" + s.wifi_client.interface + ".conf"] = {wpa_supplicant_conf(s), Access::Private, ""};
    if (s.access_point.enabled)
    {
        out[dir + "hostapd-" + s.access_point.interface + ".conf"] = {hostapd_conf(s), Access::Private, ""};
        out[net + s.access_point.interface + ".network"] = {access_point_unit(s), Access::Public, ""};
    }
    out[dir + "nftables.nft"] = {render_nftables(s, ssh_open), Access::Private, ""};
    if (!s.ntp_servers.empty())
    {
        std::string text = kHeader;
        // `prefer`: the servers of the image stay as a fallback.
        for (const auto& n : s.ntp_servers) text += "server " + n + " iburst prefer\n";
        out[dir + "chrony/zion.sources"] = {text, Access::Public, ""};
    }
    for (const auto& u : s.authorized_keys)
    {
        std::string text;
        for (const auto& k : u.keys) text += k + "\n";
        out[dir + "authorized_keys/" + u.user] = {text, Access::Public, ""};
    }
    return out;
}

// ---------------- unit files of the image ----------------

namespace
{

/// @brief Walk the assignments of a unit file.
/// @param unit File text.
/// @param f Receives section, key and value.
void each_setting(const std::string& unit, const std::function<void(const std::string&, const std::string&, const std::string&)>& f)
{
    std::istringstream in(unit);
    std::string section;
    size_t nth = 0;
    auto trim = [](std::string v) {
        v.erase(0, v.find_first_not_of(" \t\r"));
        v.erase(v.find_last_not_of(" \t\r") + 1);
        return v;
    };
    for (std::string line; std::getline(in, line);)
    {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[')
        {
            section = line.substr(1, line.find(']') - 1);
            // Each [Address] or [Route] is an object of its own.
            if (section == "Address" || section == "Route") section += "#" + std::to_string(nth++);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq != std::string::npos) f(section, trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
}

} // namespace

/// @copydoc same_unit
bool same_unit(const std::string& a, const std::string& b)
{
    auto normal = [](const std::string& unit) {
        std::multiset<std::string> out;
        each_setting(unit, [&](const std::string& s, const std::string& k, const std::string& v) {
            if (s != "Match") out.insert(s + "/" + k + "=" + v);
        });
        return out;
    };
    return normal(a) == normal(b);
}

/// @copydoc unit_matches
bool unit_matches(const std::string& unit, const std::string& ifname)
{
    bool matched = false, other = false;
    each_setting(unit, [&](const std::string& s, const std::string& k, const std::string& v) {
        if (s != "Match") return;
        if (k != "Name")
        {
            other = true;
            return;
        }
        std::istringstream in(v);
        for (std::string pattern; in >> pattern;)
            if (::fnmatch(pattern.c_str(), ifname.c_str(), 0) == 0) matched = true;
    });
    return matched && !other;
}

/// @copydoc unit_values
std::vector<std::string> unit_values(const std::string& unit, const std::string& section, const std::string& key)
{
    std::vector<std::string> out;
    each_setting(unit, [&](const std::string& s, const std::string& k, const std::string& v) {
        if (s == section && k == key) out.push_back(v);
    });
    return out;
}

} // namespace settings
} // namespace networkd
} // namespace instr
