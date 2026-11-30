#include "devices/common/safe_outputs.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <memory>

#include "crumbs/crumbs_canned_bus.hpp"
#include "crumbs/crumbs_transport.hpp"
#include "crumbs/session.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/inventory.hpp"
#include "devices/common/set_confirm.hpp"

extern "C" {
#include <bread/bread_refuse.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>

#include "crumbs.h"
}

// The safe-output sequence (#195), sent over the real transport and codec to
// canned devices, each SET confirmed from GET_ACK as setter calls are.

namespace anolis_provider_bread {
namespace {

constexpr uint8_t kRlhtAddr = 0x08;
constexpr uint8_t kDcmtAddr = 0x09;

class SafeOutputsTest : public ::testing::Test {
protected:
    void SetUp() override {
        auto canned = std::make_unique<crumbs::CrumbsCannedBus>("mock://safe-outputs-test");
        canned->add_device(kRlhtAddr, RLHT_TYPE_ID);
        canned->add_device(kDcmtAddr, DCMT_TYPE_ID);
        bus = canned.get();
        transport = std::make_unique<crumbs::CrumbsTransport>(std::move(canned));
        session = std::make_unique<crumbs::Session>(*transport,
                                                    crumbs::SessionOptions{"mock://safe-outputs-test", 0u, 50u, 0});
        ASSERT_TRUE(session->open());

        rlht.descriptor.set_device_id("rlht0");
        rlht.type = DeviceType::Rlht;
        rlht.address = kRlhtAddr;
        rlht.version.crumbs_version = CRUMBS_ACK_MIN_VERSION;
        rlht.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_REFUSES;

        dcmt.descriptor.set_device_id("dcmt0");
        dcmt.type = DeviceType::Dcmt;
        dcmt.address = kDcmtAddr;
        dcmt.version.crumbs_version = CRUMBS_ACK_MIN_VERSION;
        dcmt.capability_profile.flags = DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_REFUSES;
    }

    crumbs::CrumbsCannedBus *bus = nullptr;
    std::unique_ptr<crumbs::CrumbsTransport> transport;
    std::unique_ptr<crumbs::Session> session;
    inventory::InventoryDevice rlht;
    inventory::InventoryDevice dcmt;
};

TEST_F(SafeOutputsTest, ADcmtIsPutInOpenLoopThenStopped) {
    const safe_outputs::Result result = safe_outputs::drive(*session, dcmt);
    EXPECT_TRUE(result.ok) << result.failures;
    EXPECT_EQ(safe_outputs::to_metric(result), "set");
    EXPECT_EQ(bus->writes_of(kDcmtAddr, DCMT_OP_SET_MODE), 1);
    EXPECT_EQ(bus->writes_of(kDcmtAddr, DCMT_OP_SET_OPEN_LOOP), 1);
    EXPECT_EQ(bus->writes_of(kDcmtAddr, DCMT_OP_SET_BRAKE), 0);  // brakes are left as they are
}

TEST_F(SafeOutputsTest, AnRlhtGetsZeroSetpointsOpenLoopAndZeroDuty) {
    const safe_outputs::Result result = safe_outputs::drive(*session, rlht);
    EXPECT_TRUE(result.ok) << result.failures;
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_SETPOINTS), 1);
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_MODE), 1);
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_OPEN_DUTY), 1);
}

TEST_F(SafeOutputsTest, ARefusedStepIsReportedAndTheRestAreStillSent) {
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_ESTOP);  // set_setpoints
    const safe_outputs::Result result = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(result.ok);
    EXPECT_NE(result.failures.find("set_setpoints: "), std::string::npos) << result.failures;
    EXPECT_NE(result.failures.find("ESTOP"), std::string::npos) << result.failures;
    EXPECT_EQ(safe_outputs::to_metric(result).rfind("not set: set_setpoints: ", 0), 0u);
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_MODE), 1);
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_OPEN_DUTY), 1);
}

// #217: firmware with RLHT_CAP_SETPOINT_LIMITS refuses set_setpoints in open
// loop as WRONG_MODE and keeps the setpoints it had, which heat at the next
// switch to closed loop. The refusal counts as done only when both stored
// setpoints read 0 or less; otherwise the step fails, naming what is kept.
TEST_F(SafeOutputsTest, AWrongModeRefusalOfZeroSetpointsIsDoneOnlyWhenNoneAreKept) {
    rlht.capability_profile.flags |= RLHT_CAP_SETPOINT_LIMITS;

    // The canned board keeps 30.0 C on both channels.
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);  // set_setpoints
    const safe_outputs::Result kept = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(kept.ok);
    EXPECT_NE(kept.failures.find("WRONG_MODE"), std::string::npos) << kept.failures;
    EXPECT_NE(kept.failures.find("keeps setpoint1_c 30"), std::string::npos) << kept.failures;
    EXPECT_NE(kept.failures.find("setpoint2_c 30"), std::string::npos) << kept.failures;
    EXPECT_EQ(bus->writes_of(kRlhtAddr, RLHT_OP_SET_OPEN_DUTY), 1);

    // This drive's zero setpoints are applied; the next one is refused with
    // nothing kept, and counts as done.
    ASSERT_TRUE(safe_outputs::drive(*session, rlht).ok);
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);  // set_setpoints
    const safe_outputs::Result zeroed = safe_outputs::drive(*session, rlht);
    EXPECT_TRUE(zeroed.ok) << zeroed.failures;
    EXPECT_EQ(safe_outputs::to_metric(zeroed), "set");
}

// #217: only WRONG_MODE, only with the capability, and only a refusal: a
// held board's refusal or a frame that never arrives still fails the step.
TEST_F(SafeOutputsTest, OtherFailuresOfZeroSetpointsStillFailWithSetpointLimits) {
    rlht.capability_profile.flags |= RLHT_CAP_SETPOINT_LIMITS;
    ASSERT_TRUE(safe_outputs::drive(*session, rlht).ok);  // nothing kept from here on

    for (const uint8_t reason :
         std::initializer_list<uint8_t>{BREAD_REFUSE_ESTOP, BREAD_REFUSE_WATCHDOG_TRIP, BREAD_REFUSE_FAULT}) {
        SCOPED_TRACE(static_cast<int>(reason));
        bus->refuse_next(kRlhtAddr, reason);  // set_setpoints
        const safe_outputs::Result held = safe_outputs::drive(*session, rlht);
        EXPECT_FALSE(held.ok);
        EXPECT_EQ(held.failures.rfind("set_setpoints: ", 0), 0u) << held.failures;
    }

    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);  // set_setpoints
    bus->fail_state_reads(kRlhtAddr, 10);                  // and what it keeps cannot be read
    const safe_outputs::Result unread = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(unread.ok);
    EXPECT_NE(unread.failures.find("reading the stored values back failed"), std::string::npos) << unread.failures;
    bus->fail_state_reads(kRlhtAddr, 0);

    bus->drop_next(kRlhtAddr, kConfirmedSends);  // set_setpoints never arrives
    const safe_outputs::Result lost = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(lost.ok);
    EXPECT_EQ(lost.failures.rfind("set_setpoints: ", 0), 0u) << lost.failures;

    rlht.capability_profile.flags &= ~RLHT_CAP_SETPOINT_LIMITS;
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);  // set_setpoints
    const safe_outputs::Result unlimited = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(unlimited.ok);
    EXPECT_NE(unlimited.failures.find("WRONG_MODE"), std::string::npos) << unlimited.failures;

    // The exemption is the setpoints step's alone.
    const auto steps = adapter_for(DeviceType::Rlht).safe_output_steps();
    ASSERT_EQ(steps.size(), 3u);
    EXPECT_EQ(steps[1].wrong_mode_is_done_with_caps, 0u);
    EXPECT_EQ(steps[2].wrong_mode_is_done_with_caps, 0u);
}

// #265: an I/O failure inside the pass, then a later step's success, would
// arm a recovery that runs the pass again at the next contact, after the
// runtime's own command. The pass consumes a recovery it armed itself.
TEST_F(SafeOutputsTest, APassLeavesNoRecoveryItArmedItself) {
    rlht.capability_profile.flags |= RLHT_CAP_SETPOINT_LIMITS;
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);  // set_setpoints
    bus->fail_state_reads(kRlhtAddr, 1);                   // its read-back fails once
    const safe_outputs::Result result = safe_outputs::drive(*session, rlht);
    EXPECT_FALSE(result.ok);
    EXPECT_FALSE(session->recovery_pending(kRlhtAddr)) << "the pass armed a recovery of itself";
    EXPECT_FALSE(session->take_recovery(kRlhtAddr));

    // A recovery already pending before the pass is someone else's: it stands.
    bus->refuse_next(kRlhtAddr, BREAD_REFUSE_WRONG_MODE);
    bus->fail_state_reads(kRlhtAddr, 1);
    (void)safe_outputs::drive(*session, rlht);  // consumed, as above
    crumbs::RawFrame reply;
    bus->fail_state_reads(kRlhtAddr, 1);
    EXPECT_FALSE(session->query_read(kRlhtAddr, RLHT_OP_GET_STATE, reply));
    ASSERT_TRUE(session->query_read(kRlhtAddr, RLHT_OP_GET_STATE, reply));
    ASSERT_TRUE(session->recovery_pending(kRlhtAddr));
    (void)safe_outputs::drive(*session, rlht);
    EXPECT_TRUE(session->recovery_pending(kRlhtAddr)) << "the pass consumed a recovery it did not arm";
}

TEST_F(SafeOutputsTest, AStepThatNeverArrivesIsReported) {
    // A frame lost every send, kConfirmedSends of them, is never applied.
    const safe_outputs::Result primed = safe_outputs::drive(*session, dcmt);  // gives GET_ACK a record
    ASSERT_TRUE(primed.ok) << primed.failures;
    bus->drop_next(kDcmtAddr, kConfirmedSends);  // set_mode
    const safe_outputs::Result result = safe_outputs::drive(*session, dcmt);
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.failures.rfind("set_mode: ", 0), 0u) << result.failures;
    EXPECT_EQ(result.failures.find("set_open_loop"), std::string::npos) << result.failures;
}

}  // namespace
}  // namespace anolis_provider_bread
