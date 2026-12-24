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
 * @file daemons/istate/test/test_change_guard.cpp
 * @brief A network change is confirmed or undone, also across a power cut (§7.2)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <atomic>
#include <chrono>
#include <set>
#include <thread>

#include <gtest/gtest.h>

#include "instr/common/filesystem.h"
#include "instr/istate/core.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::istate;

namespace
{

const char* const kBase = "hostname: a\nconfirm_window_s: 30\ninterfaces:\n  - {name: end0, type: ethernet}\n";
const char* const kStatic = "interfaces:\n  - {name: end0, type: ethernet, ipv4: {method: static, addresses: [10.0.0.5/24]}}\n";

/// @brief A device: its storage survives restart(), the process does not.
struct Device
{
    SimulatedFileSystem fs;
    platform::SimulatedPlatform plat;
    ManualTimeSource ts;
    MemorySink sink;
    Logger log{sink, ts};
    std::unique_ptr<IstateCore> core;
    std::vector<std::string> sent;     ///< Documents networkd received.
    uint64_t revision = 0;             ///< Of the last one.
    bool networkd_up = true;

    Device()
    {
        restart();
    }
    void restart()
    {
        core.reset();
        IstateOptions o;
        o.pst_root = "/pst";
        o.run_dir = "/run/instrumentation";
        o.spool_max_bytes = 4096;
        core = std::make_unique<IstateCore>(o, fs, plat, ts, log);
        core->set_relay_fn([this](const std::string& daemon, const transport::GenericHubMsg& m) {
            if (!networkd_up) return false;
            if (daemon == "networkd" && m.has_config)
            {
                sent.push_back(m.config.yaml());
                revision = m.config.revision();
            }
            return true;
        });
        core->boot({{"networkd", kBase}});
    }
    void pass(double s)
    {
        ts.mono += uint64_t(s * 1e9);
        core->tick_changes();
    }
    void ack(bool applied = true, const std::string& reason = "")
    {
        transport::GenericSpokeMsg m;
        m.daemon = "networkd";
        m.type = "config_ack";
        JValue o = JValue::object();
        o.set("revision", JValue(double(revision)));
        o.set("applied", JValue(applied));
        o.set("reason", JValue(reason));
        m.payload_json = o.dump();
        core->on_spoke_msg(m);
    }
    ConfigService::SetResult set(const std::string& yaml, Origin origin = Origin::Local)
    {
        auto r = core->config_service().set("networkd", yaml, origin, false);
        if (r.ok) core->config_changed("networkd");
        return r;
    }
    bool is_static()
    {
        return core->config_service().get("networkd")->to_yaml().find("10.0.0.5/24") != std::string::npos;
    }
    std::string last_event()
    {
        const auto all = core->timeline().since(0);
        return all.empty() ? "" : all.back().detail_json;
    }
};

} // namespace

/// @brief A host setting is not in force when it is stored: the outcome comes from networkd.
TEST(ConfigProgress, FollowsTheDocumentToTheDaemon)
{
    Device d;
    d.ack(); // attached
    ASSERT_TRUE(d.set("hostname: b\n").ok);
    EXPECT_EQ(d.core->config_progress("networkd").state, "applying");
    d.ack(false, "the host name could not be set: timed out");
    EXPECT_EQ(d.core->config_progress("networkd").state, "failed");
    EXPECT_EQ(d.core->config_progress("networkd").error, "the host name could not be set: timed out");
    ASSERT_TRUE(d.set("hostname: c\n").ok);
    EXPECT_EQ(d.core->config_progress("networkd").state, "applying") << "the answer was about the change before";
    d.ack();
    EXPECT_EQ(d.core->config_progress("networkd").state, "applied");
    EXPECT_EQ(d.core->config_progress("networkd").error, "");
    d.networkd_up = false;
    ASSERT_TRUE(d.set("hostname: d\n").ok);
    EXPECT_EQ(d.core->config_progress("networkd").state, "waiting");
    d.networkd_up = true;
    ASSERT_TRUE(d.core->deliver_config("networkd"));
    d.ack();
    EXPECT_EQ(d.core->config_progress("networkd").state, "applied");
    EXPECT_EQ(d.core->config_progress("no-such-daemon").state, "");
}

/// @brief A network change that cannot be applied is undone, and the reason stays readable.
TEST(ConfigProgress, TellsWhyANetworkChangeWasUndone)
{
    Device d;
    d.ack();
    const auto r = d.set(kStatic);
    ASSERT_FALSE(r.change_id.empty());
    EXPECT_EQ(d.core->config_progress("networkd").state, "applying") << "not sent yet";
    EXPECT_EQ(d.core->config_progress("networkd").trial.change_id, r.change_id);
    d.pass(1);
    d.ack(false, "no such device");
    auto p = d.core->config_progress("networkd");
    EXPECT_EQ(p.state, "applying") << "the previous settings are on their way";
    EXPECT_EQ(p.trial.change_id, "");
    EXPECT_EQ(p.trial.undone.change_id, r.change_id);
    EXPECT_NE(p.trial.undone.reason.find("no such device"), std::string::npos);
    d.ack();
    EXPECT_EQ(d.core->config_progress("networkd").state, "applied");
}

/// @brief The reply leaves before the change goes out, and a confirmed change stays.
TEST(ChangeGuard, ConfirmedChangeStays)
{
    Device d;
    auto r = d.set(kStatic);
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_FALSE(r.change_id.empty());
    EXPECT_EQ(r.confirm_within_s, 30u);
    EXPECT_TRUE(d.sent.empty()) << "sent before the reply could get out";
    EXPECT_EQ(d.core->confirm_change(r.change_id, "op").code, Errc::Unavailable);
    d.pass(1);
    ASSERT_EQ(d.sent.size(), 1u);
    EXPECT_EQ(d.core->confirm_change(r.change_id, "op").code, Errc::Unavailable) << "sent, but not applied yet";
    d.ack();
    EXPECT_EQ(d.core->confirm_change("0000", "op").code, Errc::NotFound);
    EXPECT_TRUE(d.core->confirm_change(r.change_id, "op").ok());
    EXPECT_NE(d.last_event().find("confirmed"), std::string::npos);
    d.pass(1000);
    EXPECT_TRUE(d.is_static());
    EXPECT_EQ(d.sent.size(), 1u);
    d.restart();
    EXPECT_TRUE(d.is_static());
}

/// @brief Nobody confirms: the old settings come back with their origins and are sent out.
TEST(ChangeGuard, UnconfirmedChangeIsUndone)
{
    Device d;
    ASSERT_TRUE(d.set("hostname: mine\n").ok);
    const std::string before = d.core->config_service().get("networkd")->to_yaml();
    auto r = d.set(kStatic);
    d.pass(1);
    d.ack();
    d.pass(29);
    EXPECT_TRUE(d.is_static());
    d.pass(2);
    EXPECT_EQ(d.core->config_service().get("networkd")->to_yaml(), before);
    EXPECT_EQ(d.core->config_service().get("networkd")->origin_of("hostname"), Origin::Local);
    EXPECT_EQ(d.sent.back(), before);
    EXPECT_NE(d.last_event().find("reverted"), std::string::npos);
    EXPECT_NE(d.last_event().find(r.change_id), std::string::npos);
    EXPECT_EQ(d.core->confirm_change(r.change_id, "op").code, Errc::NotFound);
}

/// @brief The user can undo a change at once, before or after it was applied.
TEST(ChangeGuard, RevertChangeUndoesAtOnce)
{
    for (bool applied : {false, true})
    {
        Device d;
        auto r = d.set(kStatic);
        EXPECT_NE(d.last_event().find("pending"), std::string::npos);
        if (applied)
        {
            d.pass(1);
            d.ack();
        }
        EXPECT_EQ(d.core->revert_change("0000", "op").code, Errc::NotFound);
        ASSERT_TRUE(d.core->revert_change(r.change_id, "op").ok());
        EXPECT_FALSE(d.is_static());
        ASSERT_FALSE(d.sent.empty());
        EXPECT_EQ(d.sent.back().find("10.0.0.5"), std::string::npos);
        EXPECT_NE(d.last_event().find("undone by op"), std::string::npos);
        EXPECT_EQ(d.core->revert_change(r.change_id, "op").code, Errc::NotFound);
        EXPECT_EQ(d.core->confirm_change(r.change_id, "op").code, Errc::NotFound);
    }
}

/// @brief Power is lost during the window, whether or not the change had reached networkd.
TEST(ChangeGuard, PowerCutDuringTheWindowUndoesTheChange)
{
    for (bool delivered : {false, true})
    {
        Device d;
        ASSERT_TRUE(d.set(kStatic).ok);
        if (delivered)
        {
            d.pass(1);
            d.ack();
        }
        ASSERT_TRUE(d.is_static());
        d.restart();
        EXPECT_FALSE(d.is_static());
        EXPECT_TRUE(d.core->config_service().pending_change().empty());
        bool told = false;
        for (const auto& e : d.core->timeline().since(0)) told = told || e.detail_json.find("restarted before") != std::string::npos;
        EXPECT_TRUE(told);
        ASSERT_TRUE(d.set("hostname: later\n").ok);
        d.restart(); // undone once, not on every boot
        EXPECT_EQ(d.core->config_service().get("networkd")->get_string("hostname"), "later");
    }
}

/// @brief Without a way back nothing is changed.
TEST(ChangeGuard, NoJournalNoChange)
{
    Device d;
    d.fs.fail_writes_after(1);
    auto r = d.set(kStatic);
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("nothing was changed"), std::string::npos) << r.error;
    EXPECT_FALSE(d.is_static());
}

/// @brief Storage dies at any write of a change: after the restart the settings are whole, and the old ones.
TEST(ChangeGuard, CutAtAnyWriteLeadsBack)
{
    std::set<std::string> failures;
    bool stored = false;
    // The injection counts from construction, so the first ones all hit the journal.
    for (int n = 1; n <= 500 && !stored; ++n)
    {
        Device d;
        const std::string before = d.core->config_service().get("networkd")->to_yaml();
        d.fs.fail_writes_after(n);
        auto r = d.core->config_service().set("networkd", kStatic, Origin::Local, false);
        stored = r.ok;
        if (!r.ok) failures.insert(r.error);
        d.fs.reset_injections();
        d.restart();
        auto doc = d.core->config_service().get("networkd");
        ASSERT_TRUE(doc.ok()) << "write " << n << ": " << doc.error.str();
        EXPECT_EQ(doc->to_yaml(), before) << "write " << n;
    }
    EXPECT_TRUE(stored);
    EXPECT_GE(failures.size(), 3u) << "journal, document and origins were each hit";
}

/// @brief networkd refuses or cannot apply it: undone at once, not after the window.
TEST(ChangeGuard, RefusedChangeIsUndoneAtOnce)
{
    Device d;
    ASSERT_TRUE(d.set(kStatic).ok);
    d.pass(1);
    d.ack(false, "nft failed");
    EXPECT_FALSE(d.is_static());
    EXPECT_NE(d.last_event().find("nft failed"), std::string::npos);
    EXPECT_EQ(d.sent.size(), 2u);
}

/// @brief networkd is away: it gets the change when it is back, and an unapplied change never becomes final.
TEST(ChangeGuard, ChangeWaitsForNetworkd)
{
    Device d;
    d.networkd_up = false;
    ASSERT_TRUE(d.set(kStatic).ok);
    d.pass(1);
    d.pass(1);
    d.networkd_up = true;
    d.pass(1);
    EXPECT_EQ(d.sent.size(), 1u);
    d.pass(40);
    EXPECT_FALSE(d.is_static());
}

/// @brief Host settings need no confirmation and go out at once.
TEST(ChangeGuard, HarmlessChangeIsFinal)
{
    Device d;
    auto r = d.set("hostname: b\nntp: {servers: [10.0.0.1]}\n");
    ASSERT_TRUE(r.ok);
    EXPECT_TRUE(r.change_id.empty());
    EXPECT_EQ(d.sent.size(), 1u);
}

/// @brief A second change joins the first: the old id is void and undoing leads to the settings before both.
TEST(ChangeGuard, ChangesInTheWindowShareOneWayBack)
{
    Device d;
    auto first = d.set(kStatic);
    d.pass(1);
    d.ack();
    auto second = d.set("firewall: {rules: [{action: deny}]}\n");
    ASSERT_NE(second.change_id, first.change_id);
    EXPECT_EQ(d.core->confirm_change(first.change_id, "op").code, Errc::NotFound);
    d.pass(1);
    d.ack();
    d.pass(31);
    const std::string now = d.core->config_service().get("networkd")->to_yaml();
    EXPECT_EQ(now.find("10.0.0.5"), std::string::npos);
    EXPECT_EQ(now.find("deny"), std::string::npos);
    // Setting the old values by hand ends the wait.
    d.set(kStatic);
    auto back = d.set("interfaces:\n  - {name: end0, type: ethernet}\n");
    EXPECT_TRUE(back.ok);
    EXPECT_TRUE(back.change_id.empty());
    EXPECT_TRUE(d.core->config_service().pending_change().empty());
}

/// @brief A change from HQ: losing HQ undoes it, but only when HQ was there before.
TEST(ChangeGuard, HqDecidesForItsOwnChanges)
{
    for (bool before : {true, false})
        for (bool after : {true, false})
        {
            Device d;
            bool online = before;
            d.core->set_hq_online_fn([&] { return online; });
            ASSERT_TRUE(d.set(kStatic, Origin::Hq).ok);
            d.pass(1);
            d.ack();
            online = after;
            d.pass(31);
            EXPECT_EQ(d.is_static(), after || !before) << before << after;
            EXPECT_TRUE(d.core->config_service().pending_change().empty());
        }
}

/// @brief A document that breaks a rule of networkd is refused by the call that sets it, with the path.
TEST(ChangeGuard, BadSettingsAreRefusedWhenTheyAreSet)
{
    Device d;
    auto r = d.set("interfaces:\n  - {name: end0, type: ethernet, ipv4: {method: static}}\n");
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("configuration rejected (networkd): [/interfaces/0/ipv4/addresses]"), std::string::npos) << r.error;
    EXPECT_TRUE(d.sent.empty());
}

/// @brief Reports to HQ and applications hold no secret.
TEST(ChangeGuard, ReportsHoldNoSecrets)
{
    Device d;
    ASSERT_TRUE(d.set("wifi: {country: DE, client: {enabled: true, networks: [{ssid: a, security: wpa, psk: topsecret}]}}\n").ok);
    EXPECT_EQ(d.core->config_service().drift_report_json("networkd").find("topsecret"), std::string::npos);
    EXPECT_NE(without_secrets(*d.core->config_service().get("networkd")).to_yaml().find("********"), std::string::npos);
    EXPECT_NE(d.core->config_service().get("networkd")->to_yaml().find("topsecret"), std::string::npos);
}

/// @brief Spokes, the web page, the console and the main loop call in at the same time. Meant for the tsan preset.
TEST(ChangeGuard, SurvivesConcurrentCallers)
{
    char dir[] = "/tmp/zion-guard-XXXXXX";
    ASSERT_NE(::mkdtemp(dir), nullptr);
    {
        NativeFileSystem fs;
        platform::SimulatedPlatform plat;
        SystemTimeSource ts;
        MemorySink sink;
        Logger log(sink, ts);
        IstateOptions o;
        o.pst_root = std::string(dir) + "/pst";
        o.run_dir = std::string(dir) + "/run";
        IstateCore core(o, fs, plat, ts, log);
        std::atomic<uint64_t> revision{0};
        core.set_relay_fn([&](const std::string& daemon, const transport::GenericHubMsg& m) {
            if (daemon == "networkd" && m.has_config) revision = m.config.revision();
            return true;
        });
        core.boot({{"networkd", kBase}});
        std::atomic<bool> stop{false};
        std::vector<std::thread> threads;
        threads.emplace_back([&] {
            for (int i = 0; !stop; ++i)
            {
                auto r = core.config_service().set("networkd", i % 2 ? kStatic : "hostname: x\ninterfaces:\n  - {name: end0, type: ethernet}\n", Origin::Local, false);
                core.config_changed("networkd");
                (void)core.deliver_config("networkd");
                (void)core.confirm_change(r.change_id, "op");
                core.timeline().append("config_change", "op", "{}", ts); // as SetConfig does
                core.audit().append("op", "configuration-ui", "config_set", "{}", ts);
                core.audit().persist();
                core.outbox().event("test", "test", "{}");
            }
        });
        threads.emplace_back([&] {
            while (!stop)
            {
                transport::GenericSpokeMsg m;
                m.daemon = "networkd";
                m.type = "config_ack";
                m.payload_json = "{\"revision\":" + std::to_string(revision.load()) + ",\"applied\":true}";
                core.on_spoke_msg(m);
                m.type = "config_request";
                core.on_spoke_msg(m);
            }
        });
        threads.emplace_back([&] {
            while (!stop)
            {
                (void)core.timeline().since(0);
                (void)core.audit().entries();
                (void)core.budgets_json();
                (void)core.outbox().spool().pending();
                core.outbox().event("test", "test", "{}");
                core.audit().append("a", "b", "c", "{}", ts);
            }
        });
        threads.emplace_back([&] {
            while (!stop) core.tick_changes();
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        stop = true;
        for (auto& t : threads) t.join();
        EXPECT_TRUE(core.config_service().get("networkd").ok());
        EXPECT_GT(revision.load(), 0u);
    }
    NativeFileSystem().remove(dir, true);
}
