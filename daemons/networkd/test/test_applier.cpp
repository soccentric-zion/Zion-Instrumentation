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
 * @file daemons/networkd/test/test_applier.cpp
 * @brief Applying settings: what reaches the system, in which order, and what does not happen twice
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>

#include <gtest/gtest.h>

#include "instr/common/config.h"
#include "instr/networkd/applier.h"

using namespace instr;
using namespace instr::networkd;

namespace
{

/// @brief Read a file.
std::string slurp(const std::string& path)
{
    std::ifstream f(path);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// @brief A root directory with the network files of the image, and a system that answers commands.
class Device : public ::testing::Test, public CommandRunner
{
  protected:
    std::string root;
    std::vector<std::string> log;                                  ///< Commands so far.
    std::function<int(const std::string&)> fail = [](const std::string&) { return 0; };   ///< Exit code to report.
    bool ssh_active = false;
    std::unique_ptr<SystemApplier> applier;

    void SetUp() override
    {
        char dir[] = "/tmp/zion-applier-XXXXXX";
        root = ::mkdtemp(dir);
        for (const char* d : {"run/systemd/network", "run/zion-net/chrony", "run/zion-net/sshd", "run/zion-net/authorized_keys", "pst/state/networkd", "etc/systemd/network", "sys/class/net/end0", "sys/class/net/eth-vlan10", "sys/class/net/end1"})
            ASSERT_EQ(std::system(("mkdir -p " + root + "/" + d).c_str()), 0);
        ASSERT_EQ(std::system(("cp " REPO_ROOT "/daemons/networkd/test/image-network/* " + root + "/etc/systemd/network/").c_str()), 0);
        applier = std::make_unique<SystemApplier>(root, *this);
        applier->set_link_wait_s(0.1);
    }
    void TearDown() override
    {
        (void)std::system(("rm -rf " + root).c_str());
    }

    /// @brief Behave like the services: links go when deleted and come when systemd-networkd reads a netdev.
    CommandOutput run(const std::vector<std::string>& argv) override
    {
        std::string line;
        for (const auto& a : argv) line += (line.empty() ? "" : " ") + a;
        CommandOutput out;
        if (line == "systemctl is-active --quiet sshd.socket")
        {
            out.rc = ssh_active ? 0 : 3;
            return out;
        }
        log.push_back(line);
        out.rc = fail(line);
        if (out.rc) return out;
        if (argv[0] == "ip") ::rmdir((root + "/sys/class/net/" + argv.back()).c_str());
        if (line == "networkctl reload") (void)std::system(("for f in " + root + "/run/systemd/network/*.netdev; do n=$(sed -n s/^Name=//p $f 2>/dev/null); [ -n \"$n\" ] && mkdir -p " + root + "/sys/class/net/$n; done").c_str());
        if (line == "systemctl --no-ask-password start sshd.socket") ssh_active = true;
        if (line == "systemctl --no-ask-password stop sshd.socket") ssh_active = false;
        return out;
    }

    std::vector<std::string> apply(const std::string& yaml)
    {
        log.clear();
        auto doc = json_from_yaml_text(yaml);
        EXPECT_TRUE(doc.ok());
        for (const auto& i : settings::validate(*doc)) ADD_FAILURE() << i.path << ": " << i.message;
        const auto s = settings::parse(*doc);
        return applier->apply(s, s.ssh_enabled);
    }
    /// @brief Commands so far, one per line, with the root removed.
    std::string commands() const
    {
        std::string all;
        for (auto l : log)
        {
            for (size_t at; (at = l.find(root)) != std::string::npos;) l.erase(at, root.size());
            all += l + "\n";
        }
        return all;
    }
    bool exists(const std::string& path) const
    {
        return ::access((root + path).c_str(), F_OK) == 0;
    }
    mode_t mode(const std::string& path) const
    {
        struct stat st{};
        ::stat((root + path).c_str(), &st);
        return st.st_mode & 0777;
    }
    static std::string defaults()
    {
        return slurp(REPO_ROOT "/system/defaults/networkd/config.yaml");
    }
};

const char* const kUnit = "/run/systemd/network/00-zion-";

} // namespace

/// @brief First boot with the shipped settings (G12): the image's network files stay in charge and no link is touched.
TEST_F(Device, DefaultsLeaveTheNetworkAlone)
{
    EXPECT_EQ(apply(defaults()), std::vector<std::string>{});
    EXPECT_EQ(commands(), "nft -c -f /run/zion-net/nftables.nft.new\nnft -f /run/zion-net/nftables.nft.new\n");
    EXPECT_FALSE(exists(std::string(kUnit) + "end0.network"));
    EXPECT_FALSE(exists(std::string(kUnit) + "eth-vlan10.netdev"));
    EXPECT_EQ(mode("/run/zion-net/nftables.nft"), 0600u);
}

/// @brief The same settings again do nothing, also after the daemon restarts.
TEST_F(Device, SameSettingsTwiceChangeNothing)
{
    const std::string yaml = slurp(REPO_ROOT "/daemons/networkd/test/golden/layered.yaml");
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    EXPECT_NE(commands().find("networkctl reload"), std::string::npos);
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    EXPECT_EQ(commands(), "");
    SystemApplier restarted(root, *this);
    log.clear();
    EXPECT_EQ(restarted.apply(settings::parse(*json_from_yaml_text(yaml)), false), std::vector<std::string>{});
    // The files do not prove what is in force, so they are read again; no link is deleted or reconfigured.
    EXPECT_EQ(commands(), "nft -c -f /run/zion-net/nftables.nft.new\nnft -f /run/zion-net/nftables.nft.new\nnetworkctl reload\n");
}

/// @brief A static address, and the way back to the image's DHCP.
TEST_F(Device, StaticAddressAndBackToDhcp)
{
    apply(defaults());
    std::string yaml = "interfaces:\n  - name: end0\n    type: ethernet\n    ipv4: {method: static, addresses: [10.0.0.5/24], gateway: 10.0.0.1}\n  - {name: eth-vlan10, type: vlan, metric: 110, vlan: {id: 10, parent: end0}}\n";
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    EXPECT_NE(slurp(root + kUnit + "end0.network").find("Address=10.0.0.5/24"), std::string::npos);
    EXPECT_EQ(commands(), "networkctl reload\n") << "the VLAN is unchanged and must survive";
    EXPECT_EQ(apply(defaults()), std::vector<std::string>{});
    EXPECT_FALSE(exists(std::string(kUnit) + "end0.network"));
    EXPECT_EQ(commands(), "networkctl reload\n");
}

/// @brief A VLAN of the image that the settings do not name any more goes away.
TEST_F(Device, DropsTheVlanOfTheImage)
{
    EXPECT_EQ(apply("interfaces: [{name: end0, type: ethernet}]\n"), std::vector<std::string>{});
    EXPECT_NE(commands().find("ip link delete dev eth-vlan10\nnetworkctl reload\n"), std::string::npos) << commands();
    EXPECT_TRUE(exists(std::string(kUnit) + "end0.network"));
}

/// @brief systemd-networkd cannot change a VLAN in place: delete, reload, and ask the parent to add it.
TEST_F(Device, ChangedVlanIsMadeAgain)
{
    apply(defaults());
    std::string yaml = "interfaces:\n  - {name: end0, type: ethernet}\n  - {name: eth-vlan10, type: vlan, metric: 110, vlan: {id: 77, parent: end0}}\n";
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    EXPECT_EQ(commands(), "ip link delete dev eth-vlan10\nnetworkctl reload\nnetworkctl reconfigure end0\n");
}

/// @brief A tunnel keeps its key, which only systemd-networkd and this daemon can read.
TEST_F(Device, WireguardKeyIsMadeOnceAndProtected)
{
    const std::string yaml = slurp(REPO_ROOT "/daemons/networkd/test/golden/layered.yaml");
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    const std::string pub = applier->public_keys().at("wg0");
    const std::string key = slurp(root + "/pst/state/networkd/wireguard-wg0.key");
    EXPECT_EQ(key.size(), 45u);
    EXPECT_NE(pub + "\n", key);
    EXPECT_EQ(mode("/pst/state/networkd/wireguard-wg0.key"), 0600u);
    EXPECT_EQ(mode(std::string(kUnit) + "wg0.netdev"), 0640u);
    EXPECT_NE(slurp(root + kUnit + "wg0.netdev").find("PrivateKey=" + key), std::string::npos);
    SystemApplier restarted(root, *this);
    restarted.apply(settings::parse(*json_from_yaml_text(yaml)), false);
    EXPECT_EQ(restarted.public_keys().at("wg0"), pub);
    // The peers know the old key: a damaged file is an error, not a new key.
    std::ofstream(root + "/pst/state/networkd/wireguard-wg0.key") << "damaged\n";
    const auto errors = apply(yaml);
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("is damaged"), std::string::npos);
}

/// @brief Client and access point can swap the radio: the old user stops first.
TEST_F(Device, AccessPointStartsHostapdAndStopsSupplicant)
{
    ASSERT_EQ(apply("wifi: {country: DE, client: {enabled: true, interface: wlan0, networks: [{ssid: a, security: wpa, psk: \"longenough\"}]}}\n"), std::vector<std::string>{});
    EXPECT_NE(commands().find("systemctl --no-ask-password --no-block restart wpa_supplicant@wlan0.service"), std::string::npos) << commands();
    EXPECT_EQ(mode("/run/zion-net/wpa_supplicant-wlan0.conf"), 0600u);
    ASSERT_EQ(apply("wifi: {country: DE, access_point: {enabled: true, interface: wlan0, ssid: b, psk: \"longenough\"}}\n"), std::vector<std::string>{});
    const size_t stop = commands().find("stop wpa_supplicant@wlan0.service"), start = commands().find("restart hostapd@wlan0.service");
    ASSERT_NE(stop, std::string::npos) << commands();
    ASSERT_NE(start, std::string::npos) << commands();
    EXPECT_LT(stop, start);
    EXPECT_FALSE(exists("/run/zion-net/wpa_supplicant-wlan0.conf"));
}

/// @brief A dash in an interface name is escaped in the unit, and stays as it is in the file name.
TEST_F(Device, UnitNamesAreEscaped)
{
    ASSERT_EQ(apply("wifi: {country: DE, access_point: {enabled: true, interface: wl-ap-0, ssid: b, psk: \"longenough\"}}\n"), std::vector<std::string>{});
    EXPECT_NE(commands().find("restart hostapd@wl\\x2dap\\x2d0.service\n"), std::string::npos) << commands();
    EXPECT_TRUE(exists("/run/zion-net/hostapd-wl-ap-0.conf"));
    apply(defaults());
    EXPECT_NE(commands().find("stop hostapd@wl\\x2dap\\x2d0.service\n"), std::string::npos) << commands();
}

/// @brief SSH is switched at its socket, and a key that is removed is gone.
TEST_F(Device, SshFollowsTheSettings)
{
    ssh_active = true; // an image that enables it
    apply(defaults());
    EXPECT_FALSE(ssh_active);
    ASSERT_EQ(apply(slurp(REPO_ROOT "/daemons/networkd/test/golden/static.yaml")), std::vector<std::string>{});
    EXPECT_TRUE(ssh_active);
    EXPECT_NE(slurp(root + "/run/zion-net/authorized_keys/zion").find("ssh-ed25519 "), std::string::npos);
    apply(defaults());
    EXPECT_FALSE(ssh_active);
    EXPECT_FALSE(exists("/run/zion-net/authorized_keys/zion"));
}

/// @brief A script nft refuses is never loaded, the old rules stay, and the rest is applied.
TEST_F(Device, RefusedFirewallKeepsTheOldOneAndTheRestGoesOn)
{
    apply(defaults());
    const std::string before = slurp(root + "/run/zion-net/nftables.nft");
    fail = [](const std::string& c) { return c.rfind("nft -c", 0) == 0 ? 1 : 0; };
    const auto errors = apply("interfaces: [{name: end0, type: ethernet, metric: 7}]\nfirewall: {rules: [{action: deny}]}\nntp: {servers: [10.0.0.1]}\n");
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("nft -c"), std::string::npos);
    EXPECT_EQ(commands().find("nft -f"), std::string::npos);
    EXPECT_EQ(slurp(root + "/run/zion-net/nftables.nft"), before);
    EXPECT_NE(commands().find("networkctl reload"), std::string::npos);
    EXPECT_NE(commands().find("try-reload-or-restart chronyd.service"), std::string::npos);
    // And it is tried again next time.
    fail = [](const std::string&) { return 0; };
    EXPECT_EQ(apply("interfaces: [{name: end0, type: ethernet, metric: 7}]\nfirewall: {rules: [{action: deny}]}\n"), std::vector<std::string>{});
    EXPECT_NE(commands().find("nft -f"), std::string::npos);
}

/// @brief A failed reload is reported, and repeated by the next apply although the files are already right.
TEST_F(Device, FailedReloadIsRepeated)
{
    fail = [](const std::string& c) { return c == "networkctl reload" ? 1 : 0; };
    const std::string yaml = "interfaces: [{name: end0, type: ethernet, metric: 7}, {name: eth-vlan10, type: vlan, metric: 110, vlan: {id: 10, parent: end0}}]\n";
    EXPECT_EQ(apply(yaml).size(), 1u);
    fail = [](const std::string&) { return 0; };
    EXPECT_EQ(apply(yaml), std::vector<std::string>{});
    EXPECT_NE(commands().find("networkctl reload"), std::string::npos) << commands();
}

/// @brief hostnamed starts on demand: a call that finds it too slow is repeated until it answers.
TEST_F(Device, WaitsForASlowHostnamed)
{
    applier->set_service_wait_s(5, 0.01);
    int calls = 0;
    fail = [&](const std::string& c) { return c.find("SetStaticHostname") != std::string::npos && ++calls < 4 ? 124 : 0; };
    EXPECT_EQ(apply("hostname: slow-1\n"), std::vector<std::string>{});
    EXPECT_EQ(calls, 4);
}

/// @brief When it never answers, or refuses, the reason is reported and the rest is applied.
TEST_F(Device, UnsettableHostNameIsReported)
{
    applier->set_service_wait_s(0.1, 0.01);
    int calls = 0;
    fail = [&](const std::string& c) { return c.find("SetStaticHostname") != std::string::npos ? (++calls, 124) : 0; };
    auto errors = apply("hostname: never-1\ntimezone: Asia/Kathmandu\n");
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_EQ(errors[0].rfind("the host name could not be set", 0), 0u) << errors[0];
    EXPECT_GT(calls, 1);
    EXPECT_NE(commands().find("SetTimezone"), std::string::npos);
    calls = 0;
    fail = [&](const std::string& c) { return c.find("SetStaticHostname") != std::string::npos ? (++calls, 1) : 0; };
    errors = apply("hostname: never-1\n");
    EXPECT_EQ(errors.size(), 1u);
    EXPECT_EQ(calls, 1) << "a refusal is not repeated";
}

/// @brief Arguments reach a program as they are, and a program that hangs is ended.
TEST(ProcessRunnerTest, NoShellAndATimeLimit)
{
    ProcessRunner run(0.5);
    const CommandOutput echo = run.run({"echo", "$(id); `id` | x"});
    EXPECT_EQ(echo.rc, 0);
    EXPECT_EQ(echo.text, "$(id); `id` | x");
    EXPECT_EQ(run.run({"false"}).rc, 1);
    EXPECT_EQ(run.run({"zion-no-such-program"}).rc, -1);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(run.run({"sleep", "20"}).rc, 124);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
}
