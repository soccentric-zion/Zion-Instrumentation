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
 * @file test/unit/test_platform.cpp
 * @brief simulated platform and descriptor loading (REQ §5, §12)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>
#include <sys/wait.h>

#include <cstdlib>
#include <fstream>

#include "instr/common/config.h"
#include "instr/common/json.h"
#include "instr/platform/descriptors.h"
#include "instr/platform/fru.h"
#include "instr/platform/native.h"
#include "instr/platform/simulated.h"
#include "../support/fru_image.h"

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

/// @brief Health tools are started per disk and hour, not per partition and sampling round.
TEST(NativeStorage, SamplingDoesNotStartAProcessPerRound)
{
    char tpl[] = "/tmp/instr-smart-XXXXXX";
    const std::string dir = ::mkdtemp(tpl);
    auto sh = [](const std::string& c) { return ::system(c.c_str()); };
    ASSERT_EQ(sh("cd " + dir + " && mkdir -p bin dev && for d in mmcblk1 mmcblk1p1 mmcblk1p2 zram0 dm-0 sda sda1 sdb; do mkdir -p sys/class/block/$d; echo 2048 > sys/class/block/$d/size; done"
                 " && for d in mmcblk1p1 mmcblk1p2 sda1; do echo 1 > sys/class/block/$d/partition; done && touch dev/mmcblk1 dev/mmcblk1p1 dev/mmcblk1p2 dev/zram0 dev/dm-0 dev/sda dev/sda1"), 0);
    {
        std::ofstream f(dir + "/bin/smartctl");
        f << "#!/bin/sh\necho \"$*\" >> " << dir << "/calls\n"
          << "echo '{\"temperature\":{\"current\":41},\"ata_smart_attributes\":{\"table\":[{\"name\":\"Reallocated_Sector_Ct\",\"raw\":{\"value\":7}}]}}'\n";
    }
    ::chmod((dir + "/bin/smartctl").c_str(), 0755);
    const std::string path = ::getenv("PATH");
    ::setenv("PATH", (dir + "/bin:" + path).c_str(), 1);
    NativePlatform plat(dir);
    plat.set_mutations(true);
    std::map<std::string, StorageDevice> seen;
    for (int round = 0; round < 10; ++round)
    {
        seen.clear();
        for (const auto& d : plat.storage_devices()) seen[d.name] = d;
        ASSERT_EQ(seen.size(), 8u);
        EXPECT_EQ(seen["sda"].temperature_c, 41) << "round " << round;
        EXPECT_EQ(seen["sda"].reallocated_sectors, 7u) << "round " << round;
        EXPECT_TRUE(seen["sda"].smart_available);
        EXPECT_FALSE(seen["mmcblk1"].smart_available);
        EXPECT_FALSE(seen["sdb"].smart_available) << "no device node, as in the sandbox of monitord";
    }
    ::setenv("PATH", path.c_str(), 1);
    std::ifstream in(dir + "/calls");
    std::stringstream calls;
    calls << in.rdbuf();
    EXPECT_EQ(calls.str(), "-A -j /dev/sda\n");
    sh("rm -rf " + dir);
}

/// @brief One journalctl follows a unit for all rounds; new lines arrive, a broken one is not started in each round.
TEST(NativeJournal, ReadingDoesNotStartAProcessPerRound)
{
    char tpl[] = "/tmp/instr-journal-XXXXXX";
    const std::string dir = ::mkdtemp(tpl);
    {
        std::ofstream f(dir + "/journalctl");
        f << "#!/bin/sh\necho \"$*\" >> " << dir << "/calls\ncase \"$*\" in *broken*) exit 1;; esac\nexec tail -n +1 -f " << dir << "/journal\n";
    }
    ::chmod((dir + "/journalctl").c_str(), 0755);
    std::ofstream(dir + "/journal") << "one\ntwo\n";
    const std::string path = ::getenv("PATH");
    ::setenv("PATH", (dir + ":" + path).c_str(), 1);
    {
        NativePlatform plat("");
        auto until = [&](const std::vector<std::string>& want) {
            std::vector<std::string> got;
            for (int i = 0; i < 500 && got != want; ++i)
            {
                got = *plat.journal_lines("a; touch " + dir + "/pwned", 3);
                ::usleep(10000);
            }
            return got;
        };
        EXPECT_EQ(until({"one", "two"}), (std::vector<std::string>{"one", "two"}));
        std::ofstream(dir + "/journal", std::ios::app) << "three\nfour\nhal" << std::flush;
        EXPECT_EQ(until({"two", "three", "four"}), (std::vector<std::string>{"two", "three", "four"}));
        std::ofstream(dir + "/journal", std::ios::app) << "f\n" << std::flush;
        EXPECT_EQ(until({"three", "four", "half"}), (std::vector<std::string>{"three", "four", "half"}));
        for (int i = 0; i < 20; ++i)
        {
            EXPECT_TRUE(plat.journal_lines("broken", 3)->empty());
            ::usleep(5000);
        }
        (void)plat.journal_lines("system", 3);
        for (int i = 0; i < 500; ++i)
        {
            std::ifstream f(dir + "/calls");
            std::string all((std::istreambuf_iterator<char>(f)), {});
            if (all.find("warning") != std::string::npos) break;
            ::usleep(10000);
        }
    }
    ::setenv("PATH", path.c_str(), 1);
    std::ifstream in(dir + "/calls");
    std::stringstream calls;
    calls << in.rdbuf();
    EXPECT_EQ(calls.str(), "-q -n 3 --no-pager -o short --unit=a; touch " + dir + "/pwned --follow --merge\n-q -n 3 --no-pager -o short --unit=broken --follow --merge\n-q -n 3 --no-pager -o short --priority=warning --follow\n");
    struct stat st;
    EXPECT_NE(::stat((dir + "/pwned").c_str(), &st), 0);
    EXPECT_LT(::waitpid(-1, nullptr, WNOHANG), 0) << "the followers end with the platform";
    EXPECT_EQ(::system(("rm -rf " + dir).c_str()), 0);
}

/// @brief SOM and carrier EEPROM contents give serial, revision and board.
TEST(BoardIdentity, ReadFromTheEepromCopies)
{
    char tpl[] = "/tmp/instr-ident-XXXXXX";
    const std::string root = ::mkdtemp(tpl);
    NativePlatform plat(root);
    EXPECT_EQ(plat.read_factory_identity().error.code, Errc::NotFound);

    // Through the script that makes the copies, on a device tree like the board's.
    const std::string node = "/sys/firmware/devicetree/base/axi/i2c@ff030000/eeprom@5";
    const std::string script = std::string(REPO_ROOT) + "/system/libexec/instr-board-identity " + root;
    auto sh = [](const std::string& c) { return ::system(c.c_str()); };
    ASSERT_EQ(sh("cd " + root + " && mkdir -p proc/device-tree/aliases && for n in 0 1; do mkdir -p .$PWD" + node + "$n sys/firmware/devicetree/base/axi/i2c@ff030000/eeprom@5$n sys/bus/i2c/devices/1-005$n;"
                 " ln -s $PWD/sys/firmware/devicetree/base/axi/i2c@ff030000/eeprom@5$n sys/bus/i2c/devices/1-005$n/of_node;"
                 " printf '/axi/i2c@ff030000/eeprom@5%s\\0' $n > proc/device-tree/aliases/nvmem$n; done; mkdir -p sys/bus/i2c/devices/1-0033"), 0);
    EXPECT_EQ(sh(script), 0) << "EEPROMs without a driver are not an error";
    EXPECT_FALSE(plat.read_factory_identity().ok());
    auto write = [&](const char* dev, const std::string& data) { std::ofstream(root + "/sys/bus/i2c/devices/" + dev + "/eeprom", std::ios::binary) << data; };
    write("1-0050", som_image());
    EXPECT_EQ(sh(script), 0);
    auto id = plat.read_factory_identity();
    ASSERT_TRUE(id.ok()) << id.error.str();
    EXPECT_EQ(id->serial, "XFLTEST0001");
    EXPECT_EQ(id->hw_revision, "1");
    EXPECT_EQ(id->board_variant, "");
    for (const auto& c : std::vector<std::pair<std::string, std::string>>{{"SCK-KV-G", "kv260"}, {"SCK-KR-G", "kr260"}, {"OTHER", ""}})
    {
        write("1-0051", fru_image({"XILINX", c.first, "XFLCARRIER", "5066-01", "", "2"}));
        EXPECT_EQ(sh(script), 0);
        EXPECT_EQ(plat.read_factory_identity()->board_variant, c.second);
    }
    // A serial that could not be a file name or a header value is no serial.
    write("1-0050", som_image("../../etc"));
    EXPECT_EQ(sh(script), 0);
    EXPECT_FALSE(plat.read_factory_identity().ok());
    sh("rm -rf " + root);
}

/// @brief Blank, damaged and cut EEPROMs are refused; no input reads out of bounds.
TEST(BoardIdentity, DamagedImagesAreRefused)
{
    const std::string good = som_image();
    ASSERT_TRUE(parse_fru_board(good).ok());
    EXPECT_FALSE(parse_fru_board("").ok());
    EXPECT_FALSE(parse_fru_board(std::string(512, '\xff')).ok());
    EXPECT_FALSE(parse_fru_board(std::string(512, '\0')).ok());
    for (size_t i = 0; i < good.size() - 64; ++i)
    {
        std::string bad = good;
        bad[i] = char(bad[i] ^ 0x20);
        EXPECT_FALSE(parse_fru_board(bad).ok()) << "byte " << i;
        EXPECT_FALSE(parse_fru_board(good.substr(0, i)).ok()) << "length " << i;
    }
}
