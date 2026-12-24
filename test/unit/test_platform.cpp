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
 * @file test/unit/test_platform.cpp
 * @brief simulated platform and descriptor loading (REQ §5, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>

#include "instr/common/config.h"
#include "instr/common/json.h"
#include "instr/platform/descriptors.h"
#include "instr/platform/native.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::platform;

/// @brief Factory identity and entropy scripting feed first-boot provisioning paths.
TEST(SimulatedPlatform, FactoryIdentityAndEntropy)
{
    SimulatedPlatform plat;
    auto id = plat.read_factory_identity();
    ASSERT_TRUE(id.ok());
    EXPECT_EQ(id->serial, "SIM-0001");
    EXPECT_TRUE(plat.entropy_available());
    plat.set_entropy_available(false);
    EXPECT_FALSE(plat.entropy_available());
}

/// @brief GPIO/LED/USB/display/CAN controls record observable state.
TEST(SimulatedPlatform, HardwareControlObservation)
{
    SimulatedPlatform plat;
    EXPECT_TRUE(plat.gpio_set(4, true).ok());
    auto v = plat.gpio_get(4);
    ASSERT_TRUE(v.ok());
    EXPECT_TRUE(*v);
    EXPECT_TRUE(plat.led_blink("status", 10, 10, 3).ok());
    EXPECT_TRUE(plat.led_state().at("status:blink-ack"));
    EXPECT_TRUE(plat.usb_reset("1-2").ok());
    EXPECT_EQ(plat.usb_resets().size(), 1u);
    EXPECT_TRUE(plat.display_control("blank", "").ok());
    EXPECT_EQ(plat.display_commands().size(), 1u);
}

/// @brief Unit start/stop/restart calls are recorded for orchestration tests.
TEST(SimulatedPlatform, UnitOrchestrationObservation)
{
    SimulatedPlatform plat;
    EXPECT_TRUE(plat.unit_start("instr-alarms.service").ok());
    auto active = plat.unit_active("instr-alarms.service");
    ASSERT_TRUE(active.ok());
    EXPECT_TRUE(*active);
    EXPECT_TRUE(plat.unit_restart("instr-alarms.service").ok());
    EXPECT_EQ(plat.unit_restarts().size(), 1u);
}

/// @brief A device descriptor loads and validates against its schema.
TEST(Descriptors, DeviceDescriptorLoadAndValidate)
{
    auto schema = load_schema_text(R"({"type":"object","properties":{
    "board":{"type":"string"},
    "devices":{"type":"array","items":{"type":"object","properties":{
      "name":{"type":"string"},"kind":{"type":"string"},
      "controls":{"type":"array","items":{"type":"string"}},
      "checks":{"type":"array","items":{"type":"object","properties":{
        "name":{"type":"string"},"op":{"type":"string"}},"required":["name","op"]}},
      "params":{"type":"object"}},"required":["name","kind"]}}}})");
    ASSERT_TRUE(schema.ok());
    const char* yaml = R"yaml(
board: sim-board
devices:
  - name: status-led
    kind: led
    controls: [led_set, led_blink]
    checks:
      - name: blink-ack
        op: led_blink_ack
  - name: gpio-1
    kind: gpio
    params:
      line: 4
    controls: [gpio_set]
    checks:
      - name: toggle
        op: gpio_toggle_read
)yaml";
    auto d = load_device_descriptor(yaml, *schema, "devices.yaml");
    ASSERT_TRUE(d.ok());
    EXPECT_EQ(d->board, "sim-board");
    ASSERT_EQ(d->devices.size(), 2u);
    EXPECT_EQ(d->devices[1].params.at("line"), "4");
    EXPECT_EQ(d->devices[0].checks[0].op, "led_blink_ack");

    // Reject with a diagnosable error on schema violation.
    auto bad = load_device_descriptor("devices:\n  - name: x\n", *schema, "devices.yaml");
    EXPECT_FALSE(bad.ok());
    EXPECT_NE(bad.error.message.find("devices.yaml"), std::string::npos);
    EXPECT_NE(bad.error.message.find("kind"), std::string::npos);
}

/// @brief A resource profile loads with per-class intervals and budgets.
TEST(Descriptors, ResourceProfileLoad)
{
    auto schema = load_schema_text(R"({"type":"object","properties":{
    "platform_class":{"type":"string","enum":["small","medium","large"]},
    "sample_interval_default_s":{"type":"number"},
    "spool_max_bytes":{"type":"integer"},
    "sample_intervals_per_class_s":{"type":"object"}}})");
    ASSERT_TRUE(schema.ok());
    const char* yaml = R"yaml(
platform_class: small
sample_interval_default_s: 10
sample_intervals_per_class_s:
  thermal: 2
  cpu: 5
spool_max_bytes: 33554432
)yaml";
    auto p = load_resource_profile(yaml, *schema, "resource-profile.yaml");
    ASSERT_TRUE(p.ok());
    EXPECT_EQ(p->platform_class, "small");
    EXPECT_DOUBLE_EQ(p->sample_intervals_per_class_s.at("thermal"), 2.0);
    EXPECT_EQ(p->spool_max_bytes, 33554432u);
}

/// @brief A capability manifest loads and answers has() queries.
TEST(Descriptors, CapabilityManifest)
{
    auto schema = load_schema_text(R"({"type":"object","properties":{
    "board":{"type":"string"},"capabilities":{"type":"array","items":{"type":"string"}}}})");
    auto m = load_capability_manifest("board: jetson-orin\ncapabilities: [gnss, ptp, can, display]\n", *schema, "caps.yaml");
    ASSERT_TRUE(m.ok());
    EXPECT_TRUE(m->has("gnss"));
    EXPECT_FALSE(m->has("watchdog"));
}

/// @brief Units change only on a real root, and never when switched off.
TEST(MutationGate, OnlyARealRootMayBeChanged)
{
    ::unsetenv("INSTR_APPLY_NETWORK");
    EXPECT_TRUE(platform::mutation_allowed(""));
    EXPECT_TRUE(platform::mutation_allowed("/"));
    EXPECT_FALSE(platform::mutation_allowed("/tmp/x"));
    ::setenv("INSTR_APPLY_NETWORK", "1", 1);
    EXPECT_FALSE(platform::mutation_allowed("/tmp/x"));
    ::setenv("INSTR_APPLY_NETWORK", "0", 1);
    EXPECT_FALSE(platform::mutation_allowed(""));
    ::unsetenv("INSTR_APPLY_NETWORK");
    platform::NativePlatform plat("/"); // built by hand, as tests do: inert
    EXPECT_FALSE(plat.unit_restart("zion-no-such-unit.service").ok());
}

/// @brief Unit control is off unless the shipped unit file turns it on.
TEST(NativeUnits, ControlIsOffByDefault)
{
    ::unsetenv("INSTR_UNIT_CONTROL");
    ::unsetenv("INSTR_APPLY_NETWORK");
    NativePlatform plat("");
    for (const Error& e : {plat.unit_start("instr-ota.service"), plat.unit_stop("instr-ota.service"), plat.unit_restart("instr-ota.service")}) EXPECT_EQ(e.code, Errc::Unavailable);
}

/// @brief With control on, systemctl gets the unit as one argument and no job is waited for.
TEST(NativeUnits, ControlRunsSystemctlWithoutAShell)
{
    char tpl[] = "/tmp/instr-units-XXXXXX";
    const std::string dir = ::mkdtemp(tpl);
    {
        std::ofstream f(dir + "/systemctl");
        f << "#!/bin/sh\nfor a in \"$@\"; do echo \"[$a]\"; done > " << dir << "/args\ncase \"$*\" in *denied*) exit 4;; esac\n";
    }
    ::chmod((dir + "/systemctl").c_str(), 0755);
    const std::string path = ::getenv("PATH");
    ::setenv("PATH", (dir + ":" + path).c_str(), 1);
    ::setenv("INSTR_UNIT_CONTROL", "1", 1);
    NativePlatform plat("");
    EXPECT_TRUE(plat.unit_restart("instr-ota.service; touch " + dir + "/pwned").ok());
    EXPECT_FALSE(plat.unit_start("denied.service").ok());
    EXPECT_TRUE(plat.unit_restart("instr-ota.service").ok());
    ::unsetenv("INSTR_UNIT_CONTROL");
    ::setenv("PATH", path.c_str(), 1);
    std::ifstream in(dir + "/args");
    std::stringstream args;
    args << in.rdbuf();
    EXPECT_EQ(args.str(), "[--no-block]\n[--no-ask-password]\n[restart]\n[--]\n[instr-ota.service]\n");
    struct stat st;
    EXPECT_NE(::stat((dir + "/pwned").c_str(), &st), 0);
}
