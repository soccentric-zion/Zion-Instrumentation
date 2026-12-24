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
 * @file daemons/networkd/test/test_settings.cpp
 * @brief Settings document: schema, cross-field rules, golden files and fidelity to the image
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <sstream>

#include <gtest/gtest.h>

#include "instr/common/config.h"
#include "instr/common/signature.h"
#include "instr/networkd/settings.h"

using namespace instr;
using namespace instr::networkd::settings;

namespace
{

const std::string kTestDir = std::string(REPO_ROOT) + "/daemons/networkd/test";

/// @brief Read a file of the source tree.
std::string slurp(const std::string& path)
{
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// @brief All problems of a document, from schema and cross-field rules, as "path: message" lines.
std::string problems(const std::string& yaml)
{
    static const JValue schema = *load_schema_text(slurp(std::string(REPO_ROOT) + "/schemas/networkd.schema.json"));
    auto doc = json_from_yaml_text(yaml);
    if (!doc.ok()) return doc.error.str();
    std::vector<JsonValidator::Issue> bad;
    std::string out;
    if (!JsonValidator::validate(schema, *doc, &bad))
    {
        for (const auto& i : bad) out += i.path + ": " + i.message + "\n";
        return out;
    }
    for (const auto& i : validate(*doc)) out += i.path + ": " + i.message + "\n";
    return out;
}

/// @brief Render a document into one text.
std::string rendered(const std::string& yaml)
{
    const Settings s = parse(*json_from_yaml_text(yaml));
    std::string out;
    for (const auto& f : render(s, s.ssh_enabled, {{"wg0", "PRIVATE-KEY-OF-wg0"}}))
    {
        const char* access = f.second.access == Access::Public ? "public" : f.second.access == Access::Private ? "private" : "systemd-network";
        out += "=== " + f.first + " (" + access + ")\n" + f.second.text;
    }
    return out;
}

std::string iface(const std::string& body)
{
    return "interfaces:\n  - {name: end0, type: ethernet, " + body + "}\n";
}

} // namespace

/// @brief What each document turns into is reviewed as text. UPDATE_GOLDEN=1 rewrites the files.
TEST(NetworkSettings, GoldenFiles)
{
    for (const char* name : {"static", "layered", "wifi-nat"})
    {
        const std::string base = kTestDir + "/golden/" + name;
        const std::string doc = slurp(base + ".yaml");
        ASSERT_FALSE(doc.empty()) << base;
        EXPECT_EQ(problems(doc), "") << name;
        const std::string got = rendered(doc);
        if (std::getenv("UPDATE_GOLDEN")) std::ofstream(base + ".expected") << got;
        EXPECT_EQ(got, slurp(base + ".expected")) << name;
    }
}

/// @brief The shipped defaults say exactly what the network files of the image say (G12): nothing changes on first boot.
TEST(NetworkSettings, DefaultsAreTheNetworkFilesOfTheImage)
{
    const std::string yaml = slurp(std::string(REPO_ROOT) + "/system/defaults/networkd/config.yaml");
    EXPECT_EQ(problems(yaml), "");
    auto files = render(parse(*json_from_yaml_text(yaml)), false, {});
    const std::string net = std::string(kNetworkDir) + "/" + kFilePrefix;
    const std::string image = kTestDir + "/image-network/";
    const std::pair<const char*, const char*> pairs[] = {{"end0", "05-end0"}, {"eth-vlan10", "11-eth-vlan10"}, {"wlan0", "20-wlan"}};
    for (const auto& p : pairs)
    {
        const std::string unit = slurp(image + p.second + ".network");
        EXPECT_TRUE(unit_matches(unit, p.first)) << p.second;
        EXPECT_TRUE(same_unit(files[net + p.first + ".network"].text, unit)) << files[net + p.first + ".network"].text << "\n--- image\n" << unit;
    }
    EXPECT_TRUE(same_unit(files[net + "eth-vlan10.netdev"].text, slurp(image + "10-eth-vlan10.netdev")));
    // SSH is off, web is open, everything else is dropped.
    const std::string nft = files[std::string(kZionNetDir) + "/nftables.nft"].text;
    EXPECT_NE(nft.find("policy drop"), std::string::npos);
    EXPECT_NE(nft.find("tcp dport { 80, 8443 } accept"), std::string::npos);
    EXPECT_EQ(nft.find("dport 22"), std::string::npos);
}

/// @brief Every mistake is reported at the field that has it.
TEST(NetworkSettings, ProblemsNameTheField)
{
    const std::string wpa = "wifi: {country: DE, client: {enabled: true, networks: [{ssid: a, security: wpa, psk: ";
    const std::string peer = "public_key: \"AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=\"";
    const std::pair<std::string, std::string> cases[] = {
        {iface("ipv4: {method: static}"), "/interfaces/0/ipv4/addresses: "},
        {iface("ipv4: {method: static, addresses: [10.0.0.300/24]}"), "/interfaces/0/ipv4/addresses/0: 10.0.0.300/24"},
        {iface("ipv4: {method: static, addresses: [10.0.0.5]}"), "/interfaces/0/ipv4/addresses/0: "},
        {iface("ipv4: {method: static, addresses: [\"fd00::1/64\"]}"), "/interfaces/0/ipv4/addresses/0: "},
        {iface("ipv4: {method: static, addresses: [10.0.0.5/24], gateway: 10.0.1.1}"), "/interfaces/0/ipv4/gateway: 10.0.1.1 is not in the subnet"},
        {iface("ipv4: {method: dhcp, addresses: [10.0.0.5/24]}"), "/interfaces/0/ipv4/addresses: "},
        {iface("ipv4: {method: pppoe}"), "/interfaces/0/ipv4/method: "},
        {iface("vlan: {id: 5, parent: end1}"), "/interfaces/0/vlan: only allowed"},
        {iface("routes: [{destination: default}]"), "/interfaces/0/routes/0/gateway: "},
        {iface("routes: [{destination: 10.0.0.0/8, gateway: \"fd00::1\"}]"), "/interfaces/0/routes/0/gateway: "},
        {"interfaces: [{name: \"a;reboot\", type: ethernet}]", "/interfaces/0/name: "},
        {"interfaces: [{name: \"../../x\", type: ethernet}]", "/interfaces/0/name: "},
        {"interfaces: [{name: a, type: ethernet}, {name: a, type: ethernet}]", "/interfaces/1/name: a is listed twice"},
        {"interfaces: [{name: v, type: vlan}]", "/interfaces/0/vlan: required"},
        {"interfaces: [{name: v, type: vlan, vlan: {id: 5000, parent: end0}}]", "/interfaces/0/vlan/id: "},
        {"interfaces: [{name: b, type: bond, bond: {members: [end0]}}, {name: end0, type: ethernet}]", "/interfaces/0/bond/members/0: end0 is a member"},
        {"interfaces: [{name: b, type: bond, bond: {members: [e]}}, {name: c, type: bridge, bridge: {members: [e]}}]", "/interfaces/1/bridge/members/0: e is already"},
        {"wifi: {client: {enabled: true}}", "/wifi/country: "},
        {wpa + "short}]}}", "/wifi/client/networks/0/psk: "},
        {wpa + "\"********\"}]}}", "/wifi/client/networks/0/psk: this is the placeholder"},
        {wpa + "\"pass\\nword123\"}]}}", "/wifi/client/networks/0/psk: "},
        {"wifi: {country: DE, access_point: {enabled: true, ssid: x, psk: longenough, channel: 36}}", "/wifi/access_point/channel: 36 is not a 2.4GHz channel"},
        {"wireguard: [{name: wg0, addresses: [10.9.0.1/24], peers: [{" + peer + ", allowed_ips: [0.0.0.0/0]}]}]", "/wireguard/0/peers/0/allowed_ips/0: "},
        {"wireguard: [{name: wg0, addresses: [10.9.0.1/24], peers: [{public_key: nonsense, allowed_ips: []}]}]", "/wireguard/0/peers/0/public_key: "},
        {"firewall: {rules: [{action: allow, ports: \"80\"}]}", "/firewall/rules/0/ports: ports need protocol"},
        {"firewall: {rules: [{action: allow, protocol: tcp, ports: \"90-80\"}]}", "/firewall/rules/0/ports: "},
        {"firewall: {rules: [{action: allow, protocol: tcp, ports: \"80 } accept; drop\"}]}", "/firewall/rules/0/ports: "},
        {"firewall: {port_forwards: [{protocol: tcp, listen_port: 8443, destination: 10.0.0.2, destination_port: 1}]}", "/firewall/port_forwards/0/listen_port: "},
        {"dns: {servers: [1.2.3]}", "/dns/servers/0: "},
        {"ntp: {servers: [\"a b\"]}", "/ntp/servers/0: "},
        {"hostname: -bad", "/hostname: "},
        {"timezone: ../../etc/passwd", "/timezone: "},
        {"ssh: {keys_only: false}", "/ssh/keys_only: additional property"},
        {"ssh: {enabled: true}", "/ssh/authorized_keys: SSH needs at least one key"},
        {"ssh: {authorized_keys: [{user: root, keys: []}]}", "/ssh/authorized_keys/0/user: "},
        {"ssh: {authorized_keys: [{user: zion, keys: [\"ssh-ed25519 AAAAC3Nz\"]}]}", "/ssh/authorized_keys/0/keys/0: "},
        {"ssh: {authorized_keys: [{user: zion, keys: [\"command=\\\"x\\\" ssh-ed25519 AAAAC3Nz\"]}]}", "/ssh/authorized_keys/0/keys/0: "},
        {"interface: []", "/interface: additional property"},
    };
    for (const auto& c : cases)
    {
        const std::string got = problems(c.first);
        EXPECT_NE(("\n" + got).find("\n" + c.second), std::string::npos) << c.first << "\n wanted: " << c.second << "\n got:\n" << got;
    }
}

/// @brief Only sections that carry traffic need a confirmation, and spelling out a default is no change.
TEST(NetworkSettings, KnowsWhichChangesCanCutTheConnection)
{
    auto cuts = [](const std::string& a, const std::string& b) { return can_cut_connectivity(*json_from_yaml_text(a), *json_from_yaml_text(b)); };
    const std::string base = "interfaces: [{name: end0, type: ethernet}]\n";
    EXPECT_FALSE(cuts(base, base + "hostname: x\ntimezone: UTC\nntp: {servers: [a]}\nssh: {enabled: true, authorized_keys: [{user: zion, keys: [k]}]}\n"));
    EXPECT_FALSE(cuts(base, "interfaces: [{name: end0, type: ethernet, ipv4: {method: dhcp}, metric: 100}]\nfirewall: {enabled: true}\n"));
    EXPECT_TRUE(cuts(base, "interfaces: [{name: end0, type: ethernet, enabled: false}]\n"));
    EXPECT_TRUE(cuts(base, base + "dns: {servers: [10.0.0.1]}\n"));
    EXPECT_TRUE(cuts(base, base + "firewall: {rules: [{action: deny}]}\n"));
    EXPECT_TRUE(cuts(base, base + "wifi: {country: DE, client: {enabled: true}}\n"));
    EXPECT_TRUE(cuts(base, base + "wireguard: [{name: wg0, addresses: [10.0.0.1/24], peers: []}]\n"));
}

/// @brief The key derivation matches the test vector of IEEE 802.11i, annex H.4.
TEST(NetworkSettings, WpaKeyDerivation)
{
    auto key = crypto::wpa_psk("IEEE", "password");
    ASSERT_TRUE(key.ok()) << key.error.str();
    EXPECT_EQ(*key, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e");
}

/// @brief Secrets are hidden, and nothing else is.
TEST(NetworkSettings, RedactsSecrets)
{
    auto doc = json_from_yaml_text(slurp(kTestDir + "/golden/wifi-nat.yaml"));
    const std::string text = redact(*doc).dump();
    EXPECT_EQ(text.find("12345678\""), std::string::npos);
    EXPECT_EQ(text.find("s\\\\w0rd"), std::string::npos);
    EXPECT_NE(text.find("zion-setup"), std::string::npos);
    EXPECT_NE(text.find(kRedacted), std::string::npos);
    EXPECT_EQ(redact(*json_from_yaml_text(slurp(kTestDir + "/golden/layered.yaml"))).dump().find("ICEiIyQl"), std::string::npos);
}

// Zion-Configuration and others may have nftables tables of their own on the
// same device. A global flush would drop them, so scoping is a safety property.

/// @brief The script touches one table, its own, and never flushes the rest.
TEST(FirewallScoping, TouchesOnlyItsOwnTable)
{
    for (const char* doc : {"{}", "firewall: {enabled: false}", "firewall: {rules: [{action: allow, protocol: tcp, ports: \"443\"}], masquerade: [end0], port_forwards: [{protocol: tcp, listen_port: 8080, destination: 10.0.0.5, destination_port: 80}]}"})
    {
        const std::string nft = render_nftables(parse(*json_from_yaml_text(doc)), false);
        EXPECT_EQ(nft.find("flush"), std::string::npos) << nft;
        size_t tables = 0;
        for (size_t at = nft.find("table "); at != std::string::npos; at = nft.find("table ", at + 1), ++tables) EXPECT_EQ(nft.compare(at, 15, "table inet zion"), 0) << nft;
        EXPECT_GE(tables, 2u);
        // The empty declaration comes first, or the delete fails on a fresh boot.
        EXPECT_LT(nft.find("table inet zion { }"), nft.find("delete table inet zion")) << nft;
    }
}

/// @brief NAT lives in the same table, so applying again replaces it.
TEST(FirewallScoping, NatRulesAreReplacedNotAppended)
{
    const std::string nft = render_nftables(parse(*json_from_yaml_text("firewall: {port_forwards: [{protocol: tcp, listen_port: 8080, destination: 10.0.0.5, destination_port: 80}]}")), false);
    EXPECT_NE(nft.find("tcp dport 8080 dnat ip to 10.0.0.5:80"), std::string::npos) << nft;
    EXPECT_EQ(render_nftables(parse(*json_from_yaml_text("{}")), false).find("type nat"), std::string::npos);
}

/// @brief No rule can close the ways back in: they come before the rules of the user.
TEST(FirewallScoping, GeneratedFirewallAlwaysAdmitsTheTunnelAndTheWebPage)
{
    const std::string nft = render_nftables(parse(*json_from_yaml_text("wireguard: [{name: wg0, listen_port: 51820, addresses: [10.9.0.1/24], peers: []}]\nfirewall: {rules: [{action: deny, protocol: tcp}, {action: deny}]}")), false);
    const size_t deny = nft.find("meta l4proto 6 drop");
    ASSERT_NE(deny, std::string::npos) << nft;
    for (const char* keep : {"ct state established,related accept", "udp dport 51820 accept", "tcp dport { 80, 8443 } accept", "udp sport 67 udp dport 68 accept", "meta l4proto { 1, 58 } accept"}) EXPECT_LT(nft.find(keep), deny) << keep;
}
