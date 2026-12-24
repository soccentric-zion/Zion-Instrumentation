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
 * @file test/istate/test_provisioning.cpp
 * @brief provisioning state machine tests (REQ §6.2)
 * @author Sandesh Ghimire (sandesh@soccentric)
 * @date 2026
 * @copyright (C) 2026 SOCCENTRIC. Licensed under AGPL-3.0-only.
 */

#include <gtest/gtest.h>

#include "instr/common/filesystem.h"
#include "instr/istate/provisioning.h"
#include "instr/platform/simulated.h"

using namespace instr;
using namespace instr::istate;
using namespace instr::platform;

namespace
{
struct ProvFixture
{
    SimulatedFileSystem fs;
    SimulatedPlatform plat;
    BudgetManager budgets{fs, "/pst"};
    PstStore pst{fs, "/pst", budgets};
    ProvFixture()
    {
        pst.mount();
        pst.seed_defaults({{"istate", "a: 1\n"}});
    }
    void board(const std::string& serial, const std::string& variant = "kv260")
    {
        FactoryIdentity id;
        id.serial = serial;
        id.hw_revision = "1";
        id.board_variant = variant;
        id.valid = !serial.empty();
        plat.set_factory_identity(id);
    }
    /// @brief One start of istate.
    DeviceIdentity start()
    {
        Provisioner p(pst, plat);
        EXPECT_EQ(p.state(), Provisioner::State::Virgin);
        const Error e = p.establish_identity();
        EXPECT_TRUE(e.ok()) << e.str();
        EXPECT_EQ(p.state(), Provisioner::State::Operational);
        return p.identity();
    }
};
} // namespace

/// @brief The board's serial is the identity; no file, network or HQ is involved.
TEST(Provisioning, BoardSerialIsTheIdentity)
{
    ProvFixture f;
    f.board("XFLTEST0001");
    const DeviceIdentity id = f.start();
    EXPECT_EQ(id.serial, "XFLTEST0001");
    EXPECT_EQ(id.hw_revision, "1");
    EXPECT_EQ(id.board_variant, "kv260");
    EXPECT_FALSE(id.generated);
}

/// @brief One failed EEPROM read does not change who the device is.
TEST(Provisioning, IdentityIsRememberedWhenTheEepromFails)
{
    ProvFixture f;
    f.board("XFLTEST0001");
    f.start();
    f.board("");
    DeviceIdentity id = f.start();
    EXPECT_EQ(id.serial, "XFLTEST0001");
    EXPECT_EQ(id.board_variant, "kv260");
    f.board("XFLTEST0001", ""); // only the carrier fails
    EXPECT_EQ(f.start().board_variant, "kv260");
}

/// @brief A board without a serial gets one random id for life, resets included.
TEST(Provisioning, GeneratedIdIsStableAndUnique)
{
    ProvFixture a, b;
    a.board("");
    b.board("");
    const DeviceIdentity first = a.start();
    EXPECT_TRUE(first.generated);
    EXPECT_EQ(first.serial.size(), 20u);
    EXPECT_NE(first.serial, b.start().serial);
    a.fs.remove("/pst/system", true);
    a.fs.remove("/pst/state", true);
    EXPECT_EQ(a.start().serial, first.serial);
    a.board("XFLTEST0002"); // the EEPROM answers after all
    EXPECT_EQ(a.start().serial, "XFLTEST0002");
}

/// @brief No entropy: no id rather than a guessable or changing one.
TEST(Provisioning, NoIdWithoutEntropy)
{
    ProvFixture f;
    f.board("");
    f.plat.set_entropy_available(false);
    Provisioner p(f.pst, f.plat);
    EXPECT_EQ(p.establish_identity().code, Errc::Unavailable);
    EXPECT_EQ(p.state(), Provisioner::State::Virgin);
    EXPECT_TRUE(p.identity().serial.empty());
}
