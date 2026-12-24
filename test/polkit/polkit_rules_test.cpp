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
 * @file test/polkit/polkit_rules_test.cpp
 * @brief Evaluates the shipped polkit rules with the JavaScript engine polkit itself uses.
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <duktape.h>

#include <fstream>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

namespace
{

/// @brief The rules file loaded into an engine with polkit's rule API.
struct Rules
{
    duk_context* js = duk_create_heap_default();
    Rules()
    {
        std::ifstream f(std::string(REPO_ROOT) + "/system/polkit-1/rules.d/60-instrumentation.rules");
        std::ostringstream text;
        text << f.rdbuf();
        eval("var rules = []; var polkit = { Result: { YES: 'yes', NO: 'no', NOT_HANDLED: null }, addRule: function(r) { rules.push(r); } };"
             "function decide(id, user, unit, verb) {"
             "  var details = { unit: unit, verb: verb };"
             "  var action = { id: id, lookup: function(k) { return details[k]; } };"
             "  for (var i = 0; i < rules.length; i++) { var r = rules[i](action, { user: user }); if (r) return r; }"
             "  return 'default'; }");
        eval(text.str());
    }
    ~Rules()
    {
        duk_destroy_heap(js);
    }
    void eval(const std::string& code)
    {
        if (duk_peval_lstring(js, code.data(), code.size()) != 0) ADD_FAILURE() << duk_safe_to_string(js, -1);
        duk_pop(js);
    }
    std::string decide(const std::string& id, const std::string& user, const std::string& unit = "", const std::string& verb = "")
    {
        duk_get_global_string(js, "decide");
        for (const auto* a : {&id, &user, &unit, &verb}) duk_push_lstring(js, a->data(), a->size());
        if (duk_pcall(js, 4) != 0) ADD_FAILURE() << duk_safe_to_string(js, -1);
        const std::string r = duk_safe_to_string(js, -1);
        duk_pop(js);
        return r;
    }
};

const char* kUnits = "org.freedesktop.systemd1.manage-units";

} // namespace

/// @brief istate controls the suite's units with three verbs and nothing else.
TEST(PolkitRules, IstateControlsOnlyTheNamedUnits)
{
    Rules r;
    for (const char* u : {"instr-networkd", "instr-monitord", "instr-hardware", "instr-faults", "instr-alarms", "instr-logmanager", "instr-telemetry", "instr-ota", "instr-backup", "webconfigd", "zion-ota-agent", "zion-apud"})
        for (const char* v : {"start", "stop", "restart"}) EXPECT_EQ(r.decide(kUnits, "instr-istate", std::string(u) + ".service", v), "yes") << u << " " << v;
    for (const char* u : {"sshd.socket", "sshd.service", "instr-evil.service", "xinstr-ota.service", "instr-ota.service.d", "instr-otaXservice", "halt.target", "rescue.target", "poweroff.targets", "reboot.target.wants", "instr-ota.service\nsshd.service", ""}) EXPECT_EQ(r.decide(kUnits, "instr-istate", u, "start"), "default") << u;
    for (const char* u : {"reboot.target", "poweroff.target"})
    {
        EXPECT_EQ(r.decide(kUnits, "instr-istate", u, "start"), "yes") << u;
        for (const char* v : {"stop", "restart"}) EXPECT_EQ(r.decide(kUnits, "instr-istate", u, v), "default") << u << " " << v;
    }
    for (const char* v : {"kill", "set-property", "reset-failed", "restart ", ""}) EXPECT_EQ(r.decide(kUnits, "instr-istate", "instr-ota.service", v), "default") << v;
    for (const char* a : {"org.freedesktop.systemd1.manage-unit-files", "org.freedesktop.systemd1.reload-daemon", "org.freedesktop.login1.reboot", "org.freedesktop.hostname1.set-static-hostname"}) EXPECT_EQ(r.decide(a, "instr-istate", "instr-ota.service", "start"), "default") << a;
}

/// @brief networkd controls the network services and settings it applies.
TEST(PolkitRules, NetworkdControlsOnlyNetworkServices)
{
    Rules r;
    for (const char* u : {"sshd.socket", "sshd@4-10.0.0.1:22-10.0.0.2:50000.service", "chronyd.service", "wpa_supplicant@wlan0.service", "hostapd@wlan0.service", "nftables.service", "systemd-networkd.service"}) EXPECT_EQ(r.decide(kUnits, "instr-networkd", u, "restart"), "yes") << u;
    for (const char* u : {"instr-istate.service", "webconfigd.service", "sshd@.service", "sshd@a/b.service", "getty@tty1.service", "wpa_supplicant@wlan0.service\nx"}) EXPECT_EQ(r.decide(kUnits, "instr-networkd", u, "restart"), "default") << u;
    EXPECT_EQ(r.decide(kUnits, "instr-networkd", "sshd.socket", "kill"), "default");
    for (const char* u : {"reboot.target", "poweroff.target"}) EXPECT_EQ(r.decide(kUnits, "instr-networkd", u, "start"), "default") << u;
    for (const char* a : {"org.freedesktop.network1.reload", "org.freedesktop.network1.reconfigure", "org.freedesktop.hostname1.set-hostname", "org.freedesktop.hostname1.set-static-hostname", "org.freedesktop.timedate1.set-timezone"}) EXPECT_EQ(r.decide(a, "instr-networkd"), "yes") << a;
    for (const char* a : {"org.freedesktop.timedate1.set-ntp", "org.freedesktop.login1.reboot", "org.freedesktop.systemd1.manage-unit-files"}) EXPECT_EQ(r.decide(a, "instr-networkd"), "default") << a;
}

/// @brief No other user gains anything from this file.
TEST(PolkitRules, OtherUsersAreNotHandled)
{
    Rules r;
    for (const char* u : {"instr-ota", "instr-alarms", "webconfig", "zion", "root", ""})
    {
        EXPECT_EQ(r.decide(kUnits, u, "instr-ota.service", "start"), "default") << u;
        for (const char* t : {"reboot.target", "poweroff.target"}) EXPECT_EQ(r.decide(kUnits, u, t, "start"), "default") << u << " " << t;
        EXPECT_EQ(r.decide("org.freedesktop.network1.reload", u), "default") << u;
    }
}
