#include "devices/common/watchdog.hpp"

#include <gtest/gtest.h>

#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "crumbs/crumbs_canned_bus.hpp"
#include "crumbs/crumbs_transport.hpp"
#include "crumbs/session.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/inventory.hpp"

extern "C" {
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
}

namespace anolis_provider_bread::watchdog {
namespace {

class FakeTransport final : public crumbs::Transport {
public:
    struct ReadAction {
        crumbs::SessionStatus status = crumbs::SessionStatus::success();
        crumbs::RawFrame frame;
    };

    crumbs::SessionStatus open(const crumbs::SessionOptions &) override {
        open_state = true;
        return crumbs::SessionStatus::success();
    }
    void close() noexcept override { open_state = false; }
    bool is_open() const override { return open_state; }
    crumbs::SessionStatus scan(const crumbs::ScanOptions &, std::vector<crumbs::ScanResult> &out) override {
        out.clear();
        return crumbs::SessionStatus::success();
    }
    crumbs::SessionStatus send(uint8_t address, const crumbs::RawFrame &frame) override {
        sent_addresses.push_back(address);
        sent_frames.push_back(frame);
        return crumbs::SessionStatus::success();
    }
    crumbs::SessionStatus read(uint8_t, crumbs::RawFrame &frame, uint32_t) override {
        if (read_actions.empty()) {
            return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::ReadFailed, "no read action");
        }
        ReadAction action = read_actions.front();
        read_actions.pop_front();
        if (action.status) {
            frame = action.frame;
        }
        return action.status;
    }
    void delay_us(uint32_t) override {}

    bool open_state = false;
    std::vector<uint8_t> sent_addresses;
    std::vector<crumbs::RawFrame> sent_frames;
    std::deque<ReadAction> read_actions;
};

inventory::InventoryDevice make_dcmt_device(uint32_t caps_flags, int command_watchdog_ms) {
    inventory::InventoryDevice device;
    device.descriptor.set_device_id("dcmt0");
    device.type = DeviceType::Dcmt;
    device.address = 0x14;
    device.capability_profile.flags = caps_flags;
    device.command_watchdog_ms = command_watchdog_ms;
    return device;
}

TEST(WatchdogTest, CapabilityGateFollowsPerTypeFlag) {
    EXPECT_TRUE(capability_supported(make_dcmt_device(DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CMD_WATCHDOG, 0)));
    EXPECT_FALSE(capability_supported(make_dcmt_device(DCMT_CAP_BASELINE_FLAGS, 0)));

    inventory::InventoryDevice rlht;
    rlht.type = DeviceType::Rlht;
    rlht.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_CMD_WATCHDOG;
    EXPECT_TRUE(capability_supported(rlht));
    rlht.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS;
    EXPECT_FALSE(capability_supported(rlht));
}

TEST(WatchdogTest, ArmSendsSetWatchdogFrameLittleEndian) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    arm_if_configured(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), "test");

    ASSERT_EQ(transport.sent_frames.size(), 1U);
    EXPECT_EQ(transport.sent_addresses[0], 0x14u);
    EXPECT_EQ(transport.sent_frames[0].type_id, DCMT_TYPE_ID);
    EXPECT_EQ(transport.sent_frames[0].opcode, BREAD_OP_SET_WATCHDOG);
    ASSERT_EQ(transport.sent_frames[0].payload.size(), 2U);
    EXPECT_EQ(transport.sent_frames[0].payload[0], 0x88u);  // 5000 = 0x1388 LE
    EXPECT_EQ(transport.sent_frames[0].payload[1], 0x13u);
}

TEST(WatchdogTest, ArmNeverSendsClearTripEvenWhenSupported) {
    // Startup and recovery both arm through arm_if_configured. On latching
    // firmware a trip is cleared only by the operator's clear_watchdog_trip,
    // so arming must send SET_WATCHDOG and nothing else.
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    arm_if_configured(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_CLEAR_WATCHDOG_TRIP, 5000), "startup");
    arm_if_configured(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_CLEAR_WATCHDOG_TRIP, 5000),
                      "recovery");

    ASSERT_EQ(transport.sent_frames.size(), 2U);
    for (const crumbs::RawFrame &frame : transport.sent_frames) {
        EXPECT_EQ(frame.opcode, BREAD_OP_SET_WATCHDOG);
        EXPECT_NE(frame.opcode, BREAD_OP_CLEAR_WATCHDOG_TRIP);
    }
}

TEST(WatchdogTest, CannedBusTripSurvivesRearmAndClearsOnOperatorCall) {
    // Mock round trip over the real transport + CRUMBS codec: a tripped device
    // stays tripped through a re-arm and reports tripped=0 only after the
    // clear_watchdog_trip function runs.
    constexpr uint8_t kAddr = 0x14;
    auto canned = std::make_unique<crumbs::CrumbsCannedBus>("mock://watchdog-test");
    canned->add_device(kAddr, DCMT_TYPE_ID);
    crumbs::CrumbsCannedBus *bus = canned.get();
    crumbs::CrumbsTransport transport(std::move(canned));
    crumbs::Session session(transport, crumbs::SessionOptions{"mock://watchdog-test", 0u, 50u, 0});
    ASSERT_TRUE(session.open());

    const inventory::InventoryDevice device =
        make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_CLEAR_WATCHDOG_TRIP, 5000);
    arm_if_configured(session, device, "startup");
    bus->trip_watchdog(kAddr);

    WatchdogStatus status;
    ASSERT_TRUE(query_status(session, device, status));
    EXPECT_TRUE(status.armed);
    EXPECT_TRUE(status.tripped);
    EXPECT_EQ(status.trip_count, 1u);

    arm_if_configured(session, device, "recovery");
    ASSERT_TRUE(query_status(session, device, status));
    EXPECT_TRUE(status.tripped) << "re-arming must not release a latched trip";

    const AdapterCallResult cleared = call(adapter_for(device.type), &session, device, 6u, ValueMap{});
    ASSERT_TRUE(cleared.ok) << cleared.error_message;

    ASSERT_TRUE(query_status(session, device, status));
    EXPECT_FALSE(status.tripped);
    EXPECT_TRUE(status.armed);
    EXPECT_EQ(status.timeout_ms, 5000u);
    EXPECT_EQ(status.trip_count, 1u);
}

TEST(WatchdogTest, ReadBackClearSaysWhatTheDeviceReports) {
    // #199: a clear is confirmed by the status the device reports afterwards.
    constexpr uint8_t kAddr = 0x14;
    auto canned = std::make_unique<crumbs::CrumbsCannedBus>("mock://watchdog-test");
    canned->add_device(kAddr, DCMT_TYPE_ID);
    crumbs::CrumbsCannedBus *bus = canned.get();
    crumbs::CrumbsTransport transport(std::move(canned));
    crumbs::Session session(transport, crumbs::SessionOptions{"mock://watchdog-test", 0u, 50u, 0});
    ASSERT_TRUE(session.open());
    const inventory::InventoryDevice device =
        make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_CLEAR_WATCHDOG_TRIP, 5000);
    arm_if_configured(session, device, "startup");
    bus->trip_watchdog(kAddr);

    WatchdogStatus status;
    EXPECT_EQ(read_back_clear(session, device, status), ClearReadback::StillTripped);
    EXPECT_TRUE(status.tripped);

    ASSERT_TRUE(call(adapter_for(device.type), &session, device, 6u, ValueMap{}).ok);
    EXPECT_EQ(read_back_clear(session, device, status), ClearReadback::Cleared);
    EXPECT_FALSE(status.tripped);
    EXPECT_EQ(status.trip_count, 1u);
}

TEST(WatchdogTest, ReadBackClearReportsAFailedRead) {
    FakeTransport transport;  // no read action queued: the read fails
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-test", 0u, 50u, 0});
    ASSERT_TRUE(session.open());
    const inventory::InventoryDevice device = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);

    WatchdogStatus status;
    status.tripped = true;
    EXPECT_EQ(read_back_clear(session, device, status), ClearReadback::ReadFailed);
    EXPECT_TRUE(status.tripped) << "a failed read leaves `out` as it was";
}

TEST(WatchdogTest, CannedBusRejectsClearTripWithPayload) {
    // Firmware rejects a CLEAR_WATCHDOG_TRIP carrying a payload and leaves the
    // trip set; the canned bus must do the same.
    constexpr uint8_t kAddr = 0x14;
    auto canned = std::make_unique<crumbs::CrumbsCannedBus>("mock://watchdog-test");
    canned->add_device(kAddr, DCMT_TYPE_ID);
    crumbs::CrumbsCannedBus *bus = canned.get();
    crumbs::CrumbsTransport transport(std::move(canned));
    crumbs::Session session(transport, crumbs::SessionOptions{"mock://watchdog-test", 0u, 50u, 0});
    ASSERT_TRUE(session.open());

    const inventory::InventoryDevice device =
        make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_CLEAR_WATCHDOG_TRIP, 5000);
    arm_if_configured(session, device, "startup");
    bus->trip_watchdog(kAddr);

    crumbs::RawFrame bad_clear;
    bad_clear.type_id = DCMT_TYPE_ID;
    bad_clear.opcode = BREAD_OP_CLEAR_WATCHDOG_TRIP;
    bad_clear.payload = {0x00};
    ASSERT_TRUE(session.send(kAddr, bad_clear));

    WatchdogStatus status;
    ASSERT_TRUE(query_status(session, device, status));
    EXPECT_TRUE(status.tripped) << "a clear with a payload must leave the trip set";
}

// #217: with command_watchdog_lease set and WATCHDOG_LEASE advertised, the
// watchdog is armed with the 3-byte commands-only form, for both families.
TEST(WatchdogTest, ArmSendsTheCommandsOnlyLeaseWhenConfiguredAndAdvertised) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    auto dcmt = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_WATCHDOG_LEASE, 5000);
    dcmt.command_watchdog_lease = true;
    inventory::InventoryDevice rlht;
    rlht.descriptor.set_device_id("rlht0");
    rlht.type = DeviceType::Rlht;
    rlht.address = 0x13;
    rlht.capability_profile.flags = RLHT_CAP_CMD_WATCHDOG | RLHT_CAP_WATCHDOG_LEASE;
    rlht.command_watchdog_ms = 5000;
    rlht.command_watchdog_lease = true;
    EXPECT_TRUE(uses_lease(dcmt));
    EXPECT_TRUE(uses_lease(rlht));

    arm_if_configured(session, dcmt, "test");
    arm_if_configured(session, rlht, "test");

    ASSERT_EQ(transport.sent_frames.size(), 2U);
    for (const auto &frame : transport.sent_frames) {
        EXPECT_EQ(frame.opcode, BREAD_OP_SET_WATCHDOG);
        ASSERT_EQ(frame.payload.size(), BREAD_WATCHDOG_SET_LEASE_PAYLOAD_LEN);
        EXPECT_EQ(frame.payload[0], 0x88u);
        EXPECT_EQ(frame.payload[1], 0x13u);
        EXPECT_EQ(frame.payload[2], BREAD_WATCHDOG_FLAG_COMMANDS_ONLY);
    }
}

// #217: the 3-byte form only where WATCHDOG_LEASE is advertised, since older
// firmware reads 2 bytes and ignores the flags; without the setting, the
// 2-byte form as before.
TEST(WatchdogTest, ArmSendsTheTwoByteFormWithoutTheLeaseOrItsCapability) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    auto unadvertised = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);
    unadvertised.command_watchdog_lease = true;
    const auto unset = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_WATCHDOG_LEASE, 5000);
    EXPECT_FALSE(uses_lease(unadvertised));
    EXPECT_FALSE(uses_lease(unset));

    arm_if_configured(session, unadvertised, "test");
    arm_if_configured(session, unset, "test");

    ASSERT_EQ(transport.sent_frames.size(), 2U);
    for (const auto &frame : transport.sent_frames) {
        EXPECT_EQ(frame.opcode, BREAD_OP_SET_WATCHDOG);
        EXPECT_EQ(frame.payload.size(), BREAD_WATCHDOG_SET_PAYLOAD_LEN);
    }
}

// #217: under a lease CLEAR_WATCHDOG_TRIP stamps no liveness, so the lease is
// re-sent first; an unleased device gets nothing.
TEST(WatchdogTest, TheLeaseIsRefreshedBeforeATripClearOnlyWhenLeased) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    auto leased = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_WATCHDOG_LEASE, 5000);
    leased.command_watchdog_lease = true;
    refresh_lease_before_clear(session, leased);
    ASSERT_EQ(transport.sent_frames.size(), 1U);
    EXPECT_EQ(transport.sent_frames[0].opcode, BREAD_OP_SET_WATCHDOG);
    ASSERT_EQ(transport.sent_frames[0].payload.size(), BREAD_WATCHDOG_SET_LEASE_PAYLOAD_LEN);
    EXPECT_EQ(transport.sent_frames[0].payload[2], BREAD_WATCHDOG_FLAG_COMMANDS_ONLY);

    auto unadvertised = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);
    unadvertised.command_watchdog_lease = true;
    refresh_lease_before_clear(session, unadvertised);
    refresh_lease_before_clear(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_WATCHDOG_LEASE, 5000));
    EXPECT_EQ(transport.sent_frames.size(), 1U);
}

// #217: the firmware's own list of the commands that feed a lease.
TEST(WatchdogTest, OnlyTheCommandsThatCanMoveOrHeatFeedALease) {
    for (const uint8_t opcode : std::initializer_list<uint8_t>{
             DCMT_OP_SET_OPEN_LOOP, DCMT_OP_SET_BRAKE, DCMT_OP_SET_MODE, DCMT_OP_SET_SETPOINT, BREAD_OP_SET_WATCHDOG}) {
        EXPECT_TRUE(feeds_lease(DeviceType::Dcmt, opcode)) << static_cast<int>(opcode);
    }
    for (const uint8_t opcode : std::initializer_list<uint8_t>{DCMT_OP_SET_PID, BREAD_OP_CLEAR_WATCHDOG_TRIP}) {
        EXPECT_FALSE(feeds_lease(DeviceType::Dcmt, opcode)) << static_cast<int>(opcode);
    }
    for (const uint8_t opcode : std::initializer_list<uint8_t>{RLHT_OP_SET_MODE, RLHT_OP_SET_SETPOINTS,
                                                               RLHT_OP_SET_OPEN_DUTY, BREAD_OP_SET_WATCHDOG}) {
        EXPECT_TRUE(feeds_lease(DeviceType::Rlht, opcode)) << static_cast<int>(opcode);
    }
    for (const uint8_t opcode :
         std::initializer_list<uint8_t>{RLHT_OP_SET_PID, RLHT_OP_SET_PID_PCT, RLHT_OP_SET_PERIODS,
                                        RLHT_OP_SET_TC_SELECT, BREAD_OP_CLEAR_WATCHDOG_TRIP}) {
        EXPECT_FALSE(feeds_lease(DeviceType::Rlht, opcode)) << static_cast<int>(opcode);
    }
}

// #217: a leased device's lease goes out before its trip clear, which stamps
// no liveness under a lease; an unleased device's clear goes out alone.
TEST(WatchdogTest, ATripClearSendsALeasedDevicesLeaseBeforeTheClear) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());
    const std::function<bool()> send_clear = [&] {
        crumbs::RawFrame clear;
        clear.type_id = DCMT_TYPE_ID;
        clear.opcode = BREAD_OP_CLEAR_WATCHDOG_TRIP;
        return session.send(0x14, clear).ok();
    };

    auto leased = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG | DCMT_CAP_WATCHDOG_LEASE, 5000);
    leased.command_watchdog_lease = true;
    EXPECT_TRUE(clear_trip(session, leased, send_clear));
    ASSERT_EQ(transport.sent_frames.size(), 2U);
    EXPECT_EQ(transport.sent_frames[0].opcode, BREAD_OP_SET_WATCHDOG);
    EXPECT_EQ(transport.sent_frames[1].opcode, BREAD_OP_CLEAR_WATCHDOG_TRIP);

    transport.sent_frames.clear();
    EXPECT_TRUE(clear_trip(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), send_clear));
    ASSERT_EQ(transport.sent_frames.size(), 1U);
    EXPECT_EQ(transport.sent_frames[0].opcode, BREAD_OP_CLEAR_WATCHDOG_TRIP);
}

TEST(WatchdogTest, ArmIsSkippedWhenUnconfiguredOrUnsupported) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    arm_if_configured(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 0), "test");
    arm_if_configured(session, make_dcmt_device(DCMT_CAP_BASELINE_FLAGS, 5000), "test");

    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST(WatchdogTest, QueryStatusParsesReply) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    FakeTransport::ReadAction action;
    action.frame.type_id = DCMT_TYPE_ID;
    action.frame.opcode = BREAD_OP_GET_WATCHDOG;
    action.frame.payload = {1, 0x88, 0x13, 1, 3};
    transport.read_actions.push_back(action);

    WatchdogStatus status;
    ASSERT_TRUE(query_status(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), status));
    EXPECT_TRUE(status.armed);
    EXPECT_EQ(status.timeout_ms, 5000u);
    EXPECT_TRUE(status.tripped);
    EXPECT_EQ(status.trip_count, 3u);
}

// #265: the refresh after a successful read or call queries as a side query:
// its failure leaves the address unmarked. The keepalive's stays primary.
TEST(WatchdogTest, AFailedSideStatusQueryLeavesTheAddressUnmarked) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());
    const auto device = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);
    WatchdogStatus status;

    transport.read_actions.push_back({crumbs::SessionStatus::failure(crumbs::SessionErrorCode::ReadFailed, "x"), {}});
    EXPECT_FALSE(query_status(session, device, status, true));
    EXPECT_FALSE(session.last_op_failed(0x14));

    transport.read_actions.push_back({crumbs::SessionStatus::failure(crumbs::SessionErrorCode::ReadFailed, "x"), {}});
    EXPECT_FALSE(query_status(session, device, status));
    EXPECT_TRUE(session.last_op_failed(0x14));
}

TEST(WatchdogTest, QueryStatusRejectsWrongOpcode) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    FakeTransport::ReadAction action;
    action.frame.type_id = DCMT_TYPE_ID;
    action.frame.opcode = DCMT_OP_GET_STATE;
    action.frame.payload = {0};
    transport.read_actions.push_back(action);

    WatchdogStatus status;
    EXPECT_FALSE(query_status(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), status));

    const crumbs::AddressStats stats = session.stats_for(0x14u);
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.rejected, 1U);
}

TEST(WatchdogTest, QueryStatusRejectsBadPayload) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    FakeTransport::ReadAction action;
    action.frame.type_id = DCMT_TYPE_ID;
    action.frame.opcode = BREAD_OP_GET_WATCHDOG;
    action.frame.payload = {1, 0x88};
    transport.read_actions.push_back(action);

    WatchdogStatus status;
    EXPECT_FALSE(query_status(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), status));

    const crumbs::AddressStats stats = session.stats_for(0x14u);
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.rejected, 1U);
}

WatchdogStatus status_of(bool armed, bool tripped) {
    WatchdogStatus status;
    status.armed = armed;
    status.timeout_ms = armed ? 5000 : 0;
    status.tripped = tripped;
    return status;
}

TEST(WatchdogTest, RebootRearmsDisarmedUntrippedDevice) {
    // A device configured to arm boots disarmed, so armed=false on a health
    // read means it rebooted between polls (#148).
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    EXPECT_TRUE(rearm_if_rebooted(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000), status_of(false, false)));

    ASSERT_EQ(transport.sent_frames.size(), 1U);
    EXPECT_EQ(transport.sent_frames[0].opcode, BREAD_OP_SET_WATCHDOG);
    ASSERT_EQ(transport.sent_frames[0].payload.size(), 2U);
    EXPECT_EQ(transport.sent_frames[0].payload[0], 0x88u);  // 5000 = 0x1388 LE
    EXPECT_EQ(transport.sent_frames[0].payload[1], 0x13u);
}

// Collects what the provider logs at info/warning level (std::clog).
class ClogCapture {
public:
    ClogCapture() : saved_(std::clog.rdbuf(captured_.rdbuf())) {}
    ~ClogCapture() { std::clog.rdbuf(saved_); }
    ClogCapture(const ClogCapture &) = delete;
    ClogCapture &operator=(const ClogCapture &) = delete;
    std::string text() const { return captured_.str(); }

private:
    std::ostringstream captured_;
    std::streambuf *saved_;
};

TEST(WatchdogTest, DisarmedRearmLogSaysRebootOrLocalDisarm) {
    // A reboot is not the only way to read armed=false: the slice serial
    // console's WDOG=0 disarms locally too (#151). trip_count resets at boot,
    // so a nonzero count rules the reboot out.
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());
    const inventory::InventoryDevice device = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);

    std::string fresh;
    {
        const ClogCapture capture;
        EXPECT_TRUE(rearm_if_rebooted(session, device, status_of(false, false)));
        fresh = capture.text();
    }
    EXPECT_NE(fresh.find("[WARN] watchdog: dcmt0 (0x14) reports disarmed (reboot or local WDOG=0, trip_count=0)"),
              std::string::npos)
        << fresh;
    EXPECT_EQ(fresh.find("appears to have rebooted"), std::string::npos) << fresh;

    WatchdogStatus counted = status_of(false, false);
    counted.trip_count = 2;
    std::string local;
    {
        const ClogCapture capture;
        EXPECT_TRUE(rearm_if_rebooted(session, device, counted));
        local = capture.text();
    }
    EXPECT_NE(local.find("[WARN] watchdog: dcmt0 (0x14) reports disarmed (local WDOG=0: trip_count=2 rules out a "
                         "reboot)"),
              std::string::npos)
        << local;

    EXPECT_EQ(transport.sent_frames.size(), 2U);
}

TEST(WatchdogTest, RebootRearmLeavesTrippedOrArmedDeviceAlone) {
    // On firmware without CLEAR_WATCHDOG_TRIP, SET_WATCHDOG clears a trip, so
    // a re-arm from a health read must never touch a tripped device.
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    const inventory::InventoryDevice device = make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 5000);
    EXPECT_FALSE(rearm_if_rebooted(session, device, status_of(false, true)));
    EXPECT_FALSE(rearm_if_rebooted(session, device, status_of(true, true)));
    EXPECT_FALSE(rearm_if_rebooted(session, device, status_of(true, false)));

    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST(WatchdogTest, RebootRearmSkipsUnconfiguredOrUnsupportedDevice) {
    FakeTransport transport;
    crumbs::Session session(transport, crumbs::SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    EXPECT_FALSE(rearm_if_rebooted(session, make_dcmt_device(DCMT_CAP_CMD_WATCHDOG, 0), status_of(false, false)));
    EXPECT_FALSE(rearm_if_rebooted(session, make_dcmt_device(DCMT_CAP_BASELINE_FLAGS, 5000), status_of(false, false)));

    EXPECT_TRUE(transport.sent_frames.empty());
}

}  // namespace
}  // namespace anolis_provider_bread::watchdog
