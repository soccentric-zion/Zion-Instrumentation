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
 * @file daemons/networkd/include/instr/networkd/settings.h
 * @brief The settings document of networkd: model, cross-field validation and file rendering (docs/network-config.md)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "instr/common/json.h"

namespace instr
{
namespace networkd
{
/// @brief Pure logic for the settings document. Used by networkd to render files and by istate to check a document before storing it.
namespace settings
{

/// @brief Shown instead of a secret; never accepted as one.
inline constexpr const char* kRedacted = "********";
/// @brief The one nftables table networkd owns (family inet).
inline constexpr const char* kNftTable = "zion";
/// @brief Directory systemd-networkd reads before /etc/systemd/network.
inline constexpr const char* kNetworkDir = "/run/systemd/network";
/// @brief Directory for everything else networkd generates.
inline constexpr const char* kZionNetDir = "/run/zion-net";
/// @brief Prefix of every file networkd owns in kNetworkDir.
inline constexpr const char* kFilePrefix = "00-zion-";

/// @brief IPv4 or IPv6 settings of an interface.
struct IpSettings
{
    std::string method;                   ///< dhcp / auto / static / disabled.
    std::vector<std::string> addresses;   ///< CIDR, only with static.
    std::string gateway;                  ///< Default gateway, only with static.
};

/// @brief One static route.
struct Route
{
    std::string destination;              ///< CIDR or "default".
    std::string gateway;                  ///< Next hop; empty = on-link.
    std::optional<uint32_t> metric;       ///< Route metric.
};

/// @brief One entry of `interfaces`.
struct Interface
{
    std::string name;                     ///< Kernel name.
    std::string type = "ethernet";        ///< ethernet / wifi / vlan / bond / bridge.
    bool enabled = true;                  ///< False keeps the link down.
    IpSettings ipv4{"dhcp", {}, ""};      ///< IPv4.
    IpSettings ipv6{"auto", {}, ""};      ///< IPv6.
    uint32_t metric = 100;                ///< Default route metric.
    uint32_t mtu = 0;                     ///< 0 = kernel default.
    std::string mac_address;              ///< Empty = hardware address.
    std::optional<bool> required_for_online;   ///< Unset = by type.
    std::vector<Route> routes;            ///< Static routes.
    bool has_vlan = false;                ///< `vlan` section present.
    uint32_t vlan_id = 0;                 ///< VLAN tag.
    std::string vlan_parent;              ///< Carrying interface.
    bool has_bond = false;                ///< `bond` section present.
    std::string bond_mode = "active-backup";   ///< Bonding mode.
    std::string bond_primary;             ///< Preferred member.
    bool has_bridge = false;              ///< `bridge` section present.
    bool stp = false;                     ///< Spanning tree.
    std::vector<std::string> members;     ///< Bond or bridge members.
};

/// @brief One known Wi-Fi network.
struct WifiNetwork
{
    std::string ssid;                     ///< Network name.
    std::string security = "wpa";         ///< open / wpa.
    std::string psk;                      ///< Secret.
    bool hidden = false;                  ///< Probe for it by name.
    int priority = 0;                     ///< Higher is preferred.
};

/// @brief Wi-Fi client.
struct WifiClient
{
    bool enabled = false;                 ///< Master switch.
    std::string interface = "wlan0";      ///< Radio used.
    std::vector<WifiNetwork> networks;    ///< Known networks.
};

/// @brief Wi-Fi access point.
struct AccessPoint
{
    bool enabled = false;                 ///< Master switch.
    std::string interface = "wlan0";      ///< Radio used.
    std::string ssid;                     ///< Network name.
    std::string security = "wpa2";        ///< open / wpa2.
    std::string psk;                      ///< Secret.
    bool hidden = false;                  ///< Do not broadcast the name.
    std::string band = "2.4GHz";          ///< 2.4GHz / 5GHz.
    uint32_t channel = 6;                 ///< Radio channel.
    std::string address = "192.168.50.1/24";   ///< Device address on this network.
    bool dhcp_server = true;              ///< Hand out addresses.
    bool share_uplink = false;            ///< NAT for the clients.
};

/// @brief One WireGuard peer.
struct WgPeer
{
    std::string public_key;               ///< Base64.
    std::string preshared_key;            ///< Secret, optional.
    std::string endpoint;                 ///< host:port, optional.
    std::vector<std::string> allowed_ips; ///< CIDR list.
    uint32_t keepalive_s = 0;             ///< 0 = off.
};

/// @brief One WireGuard tunnel.
struct WgTunnel
{
    std::string name;                     ///< Interface name.
    bool enabled = true;                  ///< False removes the tunnel.
    std::vector<std::string> addresses;   ///< CIDR list.
    uint32_t listen_port = 0;             ///< 0 = chosen by the kernel.
    uint32_t mtu = 0;                     ///< 0 = kernel default.
    std::vector<WgPeer> peers;            ///< Peers.
};

/// @brief One firewall rule.
struct FirewallRule
{
    std::string action;                   ///< allow / deny.
    std::string protocol = "any";         ///< tcp / udp / any.
    std::string ports;                    ///< "502" or "5000-5010,8883"; empty = all.
    std::string source;                   ///< Address or CIDR; empty = any.
    std::string interface;                ///< Incoming interface; empty = all.
};

/// @brief One port forward.
struct PortForward
{
    std::string protocol;                 ///< tcp / udp.
    uint32_t listen_port = 0;             ///< Port on the device.
    std::string interface;                ///< Incoming interface; empty = all.
    std::string destination;              ///< Target IPv4 address.
    uint32_t destination_port = 0;        ///< Port on the target.
};

/// @brief Authorized keys of one user.
struct UserKeys
{
    std::string user;                     ///< Login user.
    std::vector<std::string> keys;        ///< OpenSSH public keys.
};

/// @brief The complete document.
struct Settings
{
    std::string hostname;                 ///< Empty = leave as is.
    std::string timezone;                 ///< Empty = leave as is.
    std::vector<std::string> ntp_servers; ///< chrony servers.
    bool ssh_enabled = false;             ///< SSH accepts connections.
    bool ssh_keys_only = true;            ///< Refuse passwords.
    std::vector<UserKeys> authorized_keys;   ///< Public keys per user.
    std::vector<std::string> dns_servers; ///< DNS servers.
    std::vector<std::string> dns_search;  ///< Search domains.
    bool dns_override = false;            ///< Ignore servers from DHCP.
    std::vector<Interface> interfaces;    ///< Interfaces.
    std::string wifi_country;             ///< Regulatory domain.
    WifiClient wifi_client;               ///< Wi-Fi client.
    AccessPoint access_point;             ///< Access point.
    std::vector<WgTunnel> wireguard;      ///< Tunnels.
    bool firewall_enabled = true;         ///< Input filter on.
    std::vector<FirewallRule> rules;      ///< Input rules.
    std::vector<std::string> masquerade;  ///< Outgoing interfaces with NAT.
    std::vector<PortForward> port_forwards;   ///< Forwards.
};

/// @brief One problem in a document.
struct Issue
{
    std::string path;                     ///< Slash separated path, as in schema errors.
    std::string message;                  ///< What is wrong.
};

/// @brief Read a document that satisfies the schema.
/// @param doc Document.
/// @return The settings, with defaults for what is missing.
Settings parse(const JValue& doc);

/// @brief Check the rules the schema cannot express.
/// @param doc Document that satisfies the schema.
/// @return Every problem found; empty when the document can be applied.
std::vector<Issue> validate(const JValue& doc);

/// @brief True when going from @p before to @p after can cut the connection of the person making the change.
/// @param before Document in force.
/// @param after New document.
/// @return True for a change in interfaces, dns, wifi, wireguard or firewall.
bool can_cut_connectivity(const JValue& before, const JValue& after);

/// @brief Copy of a document with every secret replaced by kRedacted.
/// @param doc Document.
/// @return The copy.
JValue redact(const JValue& doc);

/// @brief Who may read a generated file.
enum class Access
{
    Public,       ///< 0644.
    NetworkUser,  ///< 0640, group systemd-network.
    Private       ///< 0600; read by root services and networkd.
};

/// @brief A generated file.
struct File
{
    std::string text;                     ///< Contents.
    Access access = Access::Public;       ///< Readers.
    std::string netdev;                   ///< For a .netdev: the interface it creates.
};

/// @brief Render every file of the document, by absolute path.
/// @param s Valid settings.
/// @param ssh_open True while SSH accepts connections (setting or time-boxed window).
/// @param wg_private_keys Base64 private key per tunnel name.
/// @return Path to file.
std::map<std::string, File> render(const Settings& s, bool ssh_open, const std::map<std::string, std::string>& wg_private_keys);

/// @brief Render the nftables script: replaces table inet zion and touches nothing else.
/// @param s Valid settings.
/// @param ssh_open True while SSH accepts connections.
/// @return Text for `nft -f`.
std::string render_nftables(const Settings& s, bool ssh_open);

/// @brief Interfaces the document creates or changes, including parents and members it names without listing them.
/// @param s Valid settings.
/// @return Interfaces with a .network file.
std::vector<Interface> managed_interfaces(const Settings& s);

/// @brief True when two networkd unit files say the same apart from [Match], comments and order.
/// @param a Unit file text.
/// @param b Unit file text.
/// @return True when equivalent.
bool same_unit(const std::string& a, const std::string& b);

/// @brief True when the [Match] section of a .network file selects @p ifname by name alone.
/// @param unit Unit file text.
/// @param ifname Interface name.
/// @return True when it matches.
bool unit_matches(const std::string& unit, const std::string& ifname);

/// @brief Values of a key in a unit file.
/// @param unit Unit file text.
/// @param section Section name without brackets.
/// @param key Key name.
/// @return Every value, in order.
std::vector<std::string> unit_values(const std::string& unit, const std::string& section, const std::string& key);

} // namespace settings
} // namespace networkd
} // namespace instr
