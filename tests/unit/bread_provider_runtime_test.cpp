#include "core/bread_provider_runtime.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "anolis/deviceprovider/v1/health.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/provider_sdk/handlers.hpp"
#include "anolis/provider_sdk/host_check.hpp"
#include "anolis/provider_sdk/result.hpp"
#include "config/provider_config.hpp"
#include "core/host_check.hpp"
#include "core/runtime_state.hpp"
#include "crumbs/session.hpp"
#include "devices/common/adapter_helpers.hpp"
#include "devices/common/device_type.hpp"

extern "C" {
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
}

// BreadProviderRuntime tests — preserve the bread-specific coverage lost when
// core/handlers.cpp moved to the SDK: the inventory/read seam and the §8.3
// two-stage call() (build_frame validates args BEFORE the null-session guard).
// Driven in mock mode (mock:// bus_path → CrumbsTransport over a CrumbsCannedBus
// that answers real, CRC'd, padded CRUMBS wire bytes through the real decode).

namespace {

namespace adpp = anolis::deviceprovider::v1;

anolis_provider_bread::ProviderConfig make_mock_config() {
    anolis_provider_bread::ProviderConfig config;
    config.provider_name = "bread-unit-test";
    config.bus_path = "mock://unit-test";  // mock mode: no hardware
    config.discovery_mode = anolis_provider_bread::DiscoveryMode::Manual;
    config.manual_addresses = {0x08, 0x09};
    config.devices = {
        anolis_provider_bread::DeviceSpec{"rlht0", anolis_provider_bread::DeviceType::Rlht, "Left Heater", 0x08},
        anolis_provider_bread::DeviceSpec{"dcmt0", anolis_provider_bread::DeviceType::Dcmt, "Conveyor Drive", 0x09},
    };
    return config;
}

// Collects what the provider logs at info/warning level (std::clog).
class ClogCapture {
public:
    ClogCapture() : saved_(std::clog.rdbuf(captured_.rdbuf())) {}
    ~ClogCapture() { std::clog.rdbuf(saved_); }
    ClogCapture(const ClogCapture&) = delete;
    ClogCapture& operator=(const ClogCapture&) = delete;
    std::string text() const { return captured_.str(); }

private:
    std::ostringstream captured_;
    std::streambuf* saved_;
};

anolis_provider_bread::BreadProviderRuntime make_ready_runtime() {
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(make_mock_config());
    return {};
}

}  // namespace

TEST(BreadProviderRuntimeTest, InventoryAndMetadata) {
    const auto rt = make_ready_runtime();

    const auto meta = rt.metadata();
    EXPECT_EQ(meta.name, "anolis-provider-bread");
    EXPECT_EQ(meta.protocol_version, "v1");
    // The SDK advertises it; without it the runtime skips WaitReady, where
    // discovery runs.
    adpp::HelloRequest request;
    request.set_protocol_version("v1");
    adpp::Response hello;
    anolis::provider_sdk::handlers::handle_hello(request, hello, rt);
    EXPECT_EQ(hello.hello().metadata().at("supports_wait_ready"), "true");
    EXPECT_TRUE(meta.hello_extra.contains("inventory_mode"));

    EXPECT_TRUE(rt.has_device("rlht0"));
    EXPECT_FALSE(rt.has_device("nope"));
    EXPECT_EQ(rt.device_info("rlht0").device_id(), "rlht0");
    EXPECT_GT(rt.capabilities("rlht0").signals_size(), 0);

    // readiness must carry a real init_time_ms (a retired waiver depends on it).
    const auto r = rt.readiness();
    EXPECT_EQ(r.configured_device_count, 2);
    EXPECT_TRUE(r.extra_diagnostics.contains("init_time_ms"));
}

TEST(BreadProviderRuntimeTest, ReadDefaultSetThroughCannedBus) {
    auto rt = make_ready_runtime();

    // empty signal_ids -> the adapter's curated default set (§7.2); pass-through.
    const anolis::provider_sdk::AdapterReadResult result = rt.read("rlht0", {});
    ASSERT_TRUE(result.ok) << result.error_message;
    EXPECT_FALSE(result.values.empty());
    for (const auto& value : result.values) {
        EXPECT_FALSE(value.signal_id().empty());
        EXPECT_TRUE(value.has_timestamp());
    }

    const auto unknown = rt.read("ghost", {});
    EXPECT_FALSE(unknown.ok);
    EXPECT_EQ(unknown.error_code, adpp::Status::CODE_NOT_FOUND);
}

TEST(BreadProviderRuntimeTest, ReadDcmtStateThroughCannedBus) {
    auto rt = make_ready_runtime();

    // The canned DCMT state is the module major 2 layout, estop_count included.
    // Startup has stopped its motors (#195).
    const anolis::provider_sdk::AdapterReadResult result = rt.read("dcmt0", {"motor1_value", "estop_count"});
    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 2u);
    EXPECT_EQ(result.values.at(0).value().int64_value(), 0);
    EXPECT_EQ(result.values.at(1).signal_id(), "estop_count");
    EXPECT_EQ(result.values.at(1).value().uint64_value(), 0u);
}

TEST(BreadProviderRuntimeTest, CallResolutionAndArgValidation) {
    auto rt = make_ready_runtime();

    // unknown function_id -> NOT_FOUND.
    EXPECT_EQ(rt.call("rlht0", 9999, {}).error_code, adpp::Status::CODE_NOT_FOUND);

    // §8.3: a valid function called with NO args -> build_frame rejects with an
    // arg error BEFORE any transmit (every RLHT function the seeded rlht0 offers
    // requires args). This exercises the validate-before-hardware contract
    // through the runtime.
    const auto caps = rt.capabilities("rlht0");  // own the CapabilitySet (no dangling ref into a temporary)
    ASSERT_GT(caps.functions_size(), 0);
    const auto& fn = caps.functions(0);
    const auto resolved = rt.resolve_function_id("rlht0", fn.name());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(*resolved, fn.function_id());

    const auto bad_args = rt.call("rlht0", fn.function_id(), {});
    EXPECT_FALSE(bad_args.ok);
    EXPECT_TRUE(bad_args.error_code == adpp::Status::CODE_INVALID_ARGUMENT ||
                bad_args.error_code == adpp::Status::CODE_OUT_OF_RANGE)
        << "expected an arg error from build_frame, got " << bad_args.error_code << ": " << bad_args.error_message;

    EXPECT_FALSE(rt.resolve_function_id("rlht0", "no_such_fn").has_value());
}

TEST(BreadProviderRuntimeTest, ClearWatchdogTripCallableOnlyWhereAdvertised) {
    auto rt = make_ready_runtime();

    // The seeded DCMT models latching firmware (CMD_WATCHDOG + CLEAR_WATCHDOG_TRIP):
    // the zero-arg function resolves and a call goes through the canned bus.
    const auto dcmt_id = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
    ASSERT_TRUE(dcmt_id.has_value());
    const auto cleared = rt.call("dcmt0", *dcmt_id, {});
    EXPECT_TRUE(cleared.ok) << cleared.error_message;
    // No watchdog configured on dcmt0 here: the clear's read-back is not
    // cached, so health still leaves the watchdog keys out.
    EXPECT_EQ(rt.device_health("dcmt0").metrics.count("watchdog_tripped"), 0U);

    // The seeded RLHT models Slice_RLHT main's latching watchdog too: the clear
    // is function 7 there and goes through. A device without the caps is the
    // inventory tests' (ClearWatchdogTripOfferedOnlyWithBothWatchdogCaps).
    const auto rlht_id = rt.resolve_function_id("rlht0", "clear_watchdog_trip");
    ASSERT_TRUE(rlht_id.has_value());
    EXPECT_EQ(*rlht_id, 7u);
    const auto rlht_cleared = rt.call("rlht0", *rlht_id, {});
    EXPECT_TRUE(rlht_cleared.ok) << rlht_cleared.error_message;
}

// #190: the boards are fed from arming until the runtime's first read or call
// of each device, which ends the feeding and logs how long it took.
TEST(BreadProviderRuntimeTest, FirstReadEndsTheWatchdogKeepalive) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;

    std::string log;
    {
        const ClogCapture capture;
        ASSERT_TRUE(rt.read("dcmt0", {}).ok);
        ASSERT_TRUE(rt.read("dcmt0", {}).ok);
        log = capture.text();
    }
    const std::string line = "watchdog: dcmt0 (0x09) first call ";
    ASSERT_NE(log.find(line), std::string::npos) << log;
    EXPECT_EQ(log.find(line, log.find(line) + 1), std::string::npos) << log;
    EXPECT_NE(log.find("fed every 1250 ms until then"), std::string::npos) << log;

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, ArmedBoardsAreFedUntilTheFirstRead) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 40;  // dcmt0: fed every 10 ms
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;
    anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
    ASSERT_NE(session, nullptr);

    // Nothing but the keepalive talks to the bus here.
    const uint64_t at_start = session->stats_for(0x09).ok;
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    EXPECT_GE(session->stats_for(0x09).ok, at_start + 2);

    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    const uint64_t after_read = session->stats_for(0x09).ok;
    std::this_thread::sleep_for(std::chrono::milliseconds{60});
    EXPECT_EQ(session->stats_for(0x09).ok, after_read) << "the first read ends the feeding";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, FirstCallEndsTheWatchdogKeepalive) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;
    const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
    ASSERT_TRUE(clear.has_value());

    std::string log;
    {
        const ClogCapture capture;
        ASSERT_TRUE(rt.call("dcmt0", *clear, {}).ok);
        log = capture.text();
    }
    EXPECT_NE(log.find("watchdog: dcmt0 (0x09) first call "), std::string::npos) << log;

    anolis_provider_bread::runtime::reset();
}

// #217: under a commands-only lease a read feeds nothing and neither does a
// trip clear, so neither ends the keepalive; a call that applies a command
// does. Health says the lease is armed.
TEST(BreadProviderRuntimeTest, UnderALeaseOnlyAnAppliedCallEndsTheKeepalive) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 40;  // dcmt0: fed every 10 ms
    config.devices[1].command_watchdog_lease = true;
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;
    anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
    ASSERT_NE(session, nullptr);
    EXPECT_EQ(rt.device_health("dcmt0").metrics.at("watchdog_lease"), "true");

    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
    ASSERT_TRUE(clear.has_value());
    ASSERT_TRUE(rt.call("dcmt0", *clear, {}).ok);
    // set_pid_x1000 sends SET_PID, which the firmware does not count.
    anolis_provider_bread::ValueMap gains;
    for (const char* gain : {"kp1_x1000", "ki1_x1000", "kd1_x1000", "kp2_x1000", "ki2_x1000", "kd2_x1000"}) {
        gains[gain] = anolis_provider_bread::make_uint64_val(1000);
    }
    ASSERT_TRUE(rt.call("dcmt0", 5u, gains).ok);  // set_pid_x1000
    const uint64_t after_unfed_calls = session->stats_for(0x09).ok;
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    EXPECT_GE(session->stats_for(0x09).ok, after_unfed_calls + 2) << "a read, a clear or SET_PID ended the feeding";

    anolis_provider_bread::ValueMap args;
    args["motor1_pwm"] = anolis_provider_bread::make_int64_val(0);
    args["motor2_pwm"] = anolis_provider_bread::make_int64_val(0);
    ASSERT_TRUE(rt.call("dcmt0", 1u, args).ok);  // set_open_loop
    const uint64_t after_call = session->stats_for(0x09).ok;
    std::this_thread::sleep_for(std::chrono::milliseconds{60});
    EXPECT_EQ(session->stats_for(0x09).ok, after_call) << "an applied call did not end the feeding";

    anolis_provider_bread::runtime::reset();
}

// #306: the keepalive feeds a lease with a SET of its own. One between a call's
// SET and its GET_ACK made the applied call look unconfirmed. SET_PID is
// confirmed and does not end the keepalive, so it runs against every call here.
TEST(BreadProviderRuntimeTest, AKeepaliveFeedNeverComesBetweenACallAndItsConfirmation) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 4;  // dcmt0: fed every 1 ms
    config.devices[1].command_watchdog_lease = true;
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;

    anolis_provider_bread::ValueMap gains;
    for (const char* gain : {"kp1_x1000", "ki1_x1000", "kd1_x1000", "kp2_x1000", "ki2_x1000", "kd2_x1000"}) {
        gains[gain] = anolis_provider_bread::make_uint64_val(1000);
    }
    int failed = 0;
    std::string message;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds{500};
    while (std::chrono::steady_clock::now() < until) {
        const auto result = rt.call("dcmt0", 5u, gains);  // set_pid_x1000
        if (!result.ok) {
            ++failed;
            message = result.error_message;
        }
    }
    EXPECT_EQ(failed, 0) << message;

    anolis_provider_bread::runtime::reset();
}

// #217: a trip clear on a leased device re-sends the lease first, one bus
// operation more than the same clear unleased. A 60 s timeout keeps the
// keepalive's first feed 15 s away, so the clear is all the traffic.
TEST(BreadProviderRuntimeTest, ALeasedTripClearSendsTheLeaseFirst) {
    const auto clear_operations = [](bool lease) {
        auto config = make_mock_config();
        config.devices[1].command_watchdog_ms = 60000;
        config.devices[1].command_watchdog_lease = lease;
        anolis_provider_bread::runtime::reset();
        anolis_provider_bread::runtime::initialize(config);
        anolis_provider_bread::BreadProviderRuntime rt;
        anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
        const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
        if (session == nullptr || !clear.has_value()) {
            return uint64_t{0};
        }
        const uint64_t before = session->stats_for(0x09).ok;
        EXPECT_TRUE(rt.call("dcmt0", *clear, {}).ok);
        const uint64_t operations = session->stats_for(0x09).ok - before;
        anolis_provider_bread::runtime::reset();
        return operations;
    };
    const uint64_t unleased = clear_operations(false);
    ASSERT_GT(unleased, 0u);
    EXPECT_EQ(clear_operations(true), unleased + 1);
}

// #217: the mock DCMT advertises latched faults as an encoder build of
// Slice_DCMT main does, so clear_faults is offered and goes through, and the
// faults signal reads 0 with nothing latched.
TEST(BreadProviderRuntimeTest, ClearFaultsIsOfferedAndTheFaultsSignalReads) {
    auto rt = make_ready_runtime();
    const auto clear = rt.resolve_function_id("dcmt0", "clear_faults");
    ASSERT_TRUE(clear.has_value());
    EXPECT_EQ(*clear, 8u);
    EXPECT_TRUE(rt.call("dcmt0", *clear, {}).ok);
    const auto read = rt.read("dcmt0", {"faults"});
    ASSERT_TRUE(read.ok) << read.error_message;
    ASSERT_EQ(read.values.size(), 1u);
    EXPECT_EQ(read.values.at(0).value().uint64_value(), 0u);
    // The seeded RLHT advertises latched faults as Slice_RLHT main does.
    const auto rlht_clear = rt.resolve_function_id("rlht0", "clear_faults");
    ASSERT_TRUE(rlht_clear.has_value());
    EXPECT_EQ(*rlht_clear, 8u);
    EXPECT_TRUE(rt.call("rlht0", *rlht_clear, {}).ok);
    const auto rlht_read = rt.read("rlht0", {"faults"});
    ASSERT_TRUE(rlht_read.ok) << rlht_read.error_message;
    EXPECT_EQ(rlht_read.values.at(0).value().uint64_value(), 0u);
    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, SeededHealthOmitsModuleVersion) {
    // module_version reports what a device said at probe; mock inventory is
    // config-seeded, so no device said anything and the metric is absent even
    // though the descriptor still carries a module_version tag.
    const auto rt = make_ready_runtime();
    const auto health = rt.device_health("rlht0");
    EXPECT_EQ(health.metrics.count("module_version"), 0U);
    EXPECT_EQ(health.metrics.count("firmware_version"), 0U);
    EXPECT_EQ(health.metrics.at("type_id"), "bread.rlht");
}

namespace {

// A device's cached watchdog reading, made `age` old: a stand-in for time
// passing, so a test can reach the refresh interval without waiting it out.
void age_watchdog_reading(const std::string& device_id, std::chrono::seconds age) {
    const auto state = anolis_provider_bread::runtime::snapshot();
    const auto reading = state.watchdog_readings.find(device_id);
    ASSERT_NE(reading, state.watchdog_readings.end());
    anolis_provider_bread::runtime::record_watchdog_reading(device_id, reading->second.status,
                                                            std::chrono::steady_clock::now() - age);
}

int64_t status_age_ms(const anolis::provider_sdk::DeviceHealthExtra& health) {
    return std::stoll(health.metrics.at("watchdog_status_age_ms"));
}

}  // namespace

TEST(BreadProviderRuntimeTest, HealthReportsTheReadingTakenAtStartupWithItsAge) {
    // #199: startup reads each armed watchdog once after arming, so health has
    // a reading before the runtime's first read (its startup check needs one).
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0; rlht0 has none
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    const anolis_provider_bread::BreadProviderRuntime rt;

    const auto dcmt = rt.device_health("dcmt0");
    EXPECT_EQ(dcmt.metrics.at("watchdog_armed"), "true");
    EXPECT_EQ(dcmt.metrics.at("watchdog_lease"), "false");
    EXPECT_EQ(dcmt.metrics.at("watchdog_timeout_ms"), "5000");
    EXPECT_EQ(dcmt.metrics.at("watchdog_tripped"), "false");
    EXPECT_EQ(dcmt.metrics.at("watchdog_trip_count"), "0");
    EXPECT_GE(status_age_ms(dcmt), 0);
    EXPECT_LT(status_age_ms(dcmt), 5000);

    // No watchdog configured: no reading, so the five keys are absent together.
    const auto rlht = rt.device_health("rlht0");
    for (const char* key : {"watchdog_armed", "watchdog_lease", "watchdog_timeout_ms", "watchdog_tripped",
                            "watchdog_trip_count", "watchdog_status_age_ms"}) {
        EXPECT_EQ(rlht.metrics.count(key), 0U) << key;
    }

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, HealthDoesNoBusIoAndKeepsTheLastReadingWhileTheDeviceFails) {
    // #199, #238: health reports the cached reading and touches no bus, so a
    // GetHealth on a dark bus cannot wait out a status query per device.
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    const anolis_provider_bread::BreadProviderRuntime rt;

    anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
    ASSERT_NE(session, nullptr);
    const auto io_count = [&]() {
        const auto stats = session->stats_for(0x09);
        return stats.ok + stats.failed + stats.rejected;
    };

    const auto before = io_count();
    const auto first = rt.device_health("dcmt0");
    EXPECT_EQ(io_count(), before) << "health touched the bus";

    // A query for a reply the canned device has none for fails, as a dead bus
    // would.
    anolis_provider_bread::crumbs::RawFrame frame;
    ASSERT_FALSE(session->query_read(0x09, 0x7E, frame));
    ASSERT_TRUE(session->last_op_failed(0x09));

    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    const auto failing_before = io_count();
    const auto failing = rt.device_health("dcmt0");
    EXPECT_EQ(io_count(), failing_before) << "health touched the bus";
    EXPECT_EQ(failing.metrics.at("watchdog_armed"), "true") << "the last reading is kept";
    EXPECT_GE(status_age_ms(failing), status_age_ms(first) + 20) << "and its age keeps growing";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, AReadRefreshesAStaleReadingAndLeavesAFreshOne) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
    ASSERT_NE(session, nullptr);

    // A fresh reading: the read leaves it alone, so its age keeps growing.
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    auto ok_before = session->stats_for(0x09).ok;
    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    const auto fresh_ops = session->stats_for(0x09).ok - ok_before;
    EXPECT_GE(status_age_ms(rt.device_health("dcmt0")), 20) << "a fresh reading was refreshed";

    // A reading past the refresh interval: the read refreshes it.
    age_watchdog_reading("dcmt0", std::chrono::seconds{6});
    EXPECT_GE(status_age_ms(rt.device_health("dcmt0")), 6000);
    ok_before = session->stats_for(0x09).ok;
    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    EXPECT_EQ(session->stats_for(0x09).ok - ok_before, fresh_ops + 1) << "one status read added";
    EXPECT_LT(status_age_ms(rt.device_health("dcmt0")), 5000);

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, AClearReadsTheStatusBackIntoTheCacheBeforeAnswering) {
    // anolis-provider-sdk docs/metrics.md, "Clearing a trip": health reports
    // the cached reading, so the clear updates it from the device's reply.
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
    ASSERT_TRUE(clear.has_value());

    age_watchdog_reading("dcmt0", std::chrono::seconds{60});
    const auto cleared = rt.call("dcmt0", *clear, {});
    ASSERT_TRUE(cleared.ok) << cleared.error_message;
    const auto health = rt.device_health("dcmt0");
    EXPECT_EQ(health.metrics.at("watchdog_tripped"), "false");
    EXPECT_LT(status_age_ms(health), 5000) << "the clear did not refresh the cached reading";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, ARefreshRearmsADeviceThatRebootedDisarmed) {
    // #148: a slice that reboots between polls comes back disarmed with no
    // failed operation, so the session's recovery signal never fires. The
    // status refresh on the read path sees armed=false and re-arms it.
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;  // dcmt0
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    auto rt = anolis_provider_bread::BreadProviderRuntime{};

    EXPECT_EQ(rt.device_health("dcmt0").metrics.at("watchdog_armed"), "true");

    // Model the reboot: the device is disarmed and nothing failed on the bus.
    anolis_provider_bread::crumbs::Session* session = anolis_provider_bread::runtime::session();
    ASSERT_NE(session, nullptr);
    anolis_provider_bread::crumbs::RawFrame disarm;
    disarm.type_id = DCMT_TYPE_ID;
    disarm.opcode = BREAD_OP_SET_WATCHDOG;
    disarm.payload = {0, 0};
    ASSERT_TRUE(session->send(0x09, disarm));
    EXPECT_FALSE(session->take_recovery(0x09));

    // The refresh that saw the reboot caches what the device said ...
    age_watchdog_reading("dcmt0", std::chrono::seconds{6});
    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    EXPECT_EQ(rt.device_health("dcmt0").metrics.at("watchdog_armed"), "false");
    // ... and re-armed it, which the next refresh shows.
    age_watchdog_reading("dcmt0", std::chrono::seconds{6});
    ASSERT_TRUE(rt.read("dcmt0", {}).ok);
    const auto after = rt.device_health("dcmt0");
    EXPECT_EQ(after.metrics.at("watchdog_armed"), "true");
    EXPECT_EQ(after.metrics.at("watchdog_timeout_ms"), "5000");

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, HealthReportsHowSetsAreConfirmed) {
    // #134: a successful call carries no message to the runtime, so health is
    // where a device's confirmation mode shows. Seeded mock devices report the
    // provider's own CRUMBS version (GET_ACK capable). The mock RLHT advertises
    // REFUSES, as Slice_RLHT main does, so its SETs are acknowledged; the mock
    // DCMT doesn't, so its are confirmed by delivery only.
    const auto rt = make_ready_runtime();
    EXPECT_EQ(rt.device_health("rlht0").metrics.at("set_confirmation"), "acknowledged");
    EXPECT_EQ(rt.device_health("dcmt0").metrics.at("set_confirmation"), "delivery_only");
}

TEST(BreadProviderRuntimeTest, MockModeHasNoHostRequirements) {
    const auto rt = make_ready_runtime();
    EXPECT_TRUE(anolis_provider_bread::check_host(make_mock_config()).empty());

    const auto r = rt.readiness();
    EXPECT_TRUE(r.ready);
    EXPECT_EQ(r.extra_diagnostics.at("host_check"), "ok");
    EXPECT_FALSE(r.extra_diagnostics.contains("host_unmet"));
    EXPECT_FALSE(rt.provider_health().state.has_value());
}

#if defined(__linux__)
TEST(BreadProviderRuntimeTest, MissingBusStaysUpNotReady) {
    // A real (non-mock) bus path that does not exist: startup must not throw.
    // The provider stays up with no devices, every configured device reported
    // missing with the reason, and says why in readiness and provider health
    // (executable profile v1 §6) instead of exiting into a runtime crash loop.
    auto config = make_mock_config();
    config.bus_path = "/nonexistent-anolis-test/i2c-9";
    config.max_bus_hz = 50000;

    const auto reqs = anolis_provider_bread::check_host(config);
    ASSERT_EQ(reqs.size(), 3U);  // present, access, clock (a maximum is set)
    EXPECT_EQ(anolis::provider_sdk::host_check::exit_code(reqs), 1);

    anolis_provider_bread::runtime::reset();
    ASSERT_NO_THROW(anolis_provider_bread::runtime::initialize(config));
    const anolis_provider_bread::BreadProviderRuntime rt;

    EXPECT_TRUE(rt.list_device_ids().empty());
    EXPECT_EQ(anolis_provider_bread::runtime::session(), nullptr);

    const auto r = rt.readiness();
    EXPECT_FALSE(r.ready);
    EXPECT_EQ(r.extra_diagnostics.at("ready"), "false");
    EXPECT_EQ(r.extra_diagnostics.at("host_check"), "unmet");
    EXPECT_NE(r.extra_diagnostics.at("host_unmet").find("i2c.bus_present"), std::string::npos);
    ASSERT_EQ(r.failed_devices.size(), 2U);
    for (const auto& failed : r.failed_devices) {
        EXPECT_NE(failed.reason.find("host requirements unmet"), std::string::npos) << failed.reason;
    }

    const auto health = rt.provider_health();
    ASSERT_TRUE(health.state.has_value());
    EXPECT_EQ(*health.state, adpp::ProviderHealth::STATE_DEGRADED);
    ASSERT_TRUE(health.message.has_value());
    EXPECT_NE(health.message->find("i2c.bus_present"), std::string::npos) << *health.message;

    // What the runtime gets: the SDK computes DEGRADED from the missing devices
    // too, and must not replace the reason with its own (#298).
    adpp::Response response;
    anolis::provider_sdk::handlers::handle_get_health({}, response, rt);
    const auto& provider = response.get_health().provider();
    EXPECT_EQ(provider.state(), adpp::ProviderHealth::STATE_DEGRADED);
    EXPECT_NE(provider.message().find("i2c.bus_present"), std::string::npos) << provider.message();

    anolis_provider_bread::runtime::reset();
}
#else
// Off Linux there is no hardware bus: a hardware bus_path leaves the provider
// up and not ready with the reason, not serving the config-seeded inventory
// as if the configured devices answered (#200).
TEST(BreadProviderRuntimeTest, AHardwareBusPathOffLinuxStaysUpNotReady) {
    auto config = make_mock_config();
    config.bus_path = "/dev/i2c-1";

    anolis_provider_bread::runtime::reset();
    ASSERT_NO_THROW(anolis_provider_bread::runtime::initialize(config));
    const anolis_provider_bread::BreadProviderRuntime rt;

    EXPECT_TRUE(rt.list_device_ids().empty());
    EXPECT_EQ(anolis_provider_bread::runtime::session(), nullptr);

    const auto r = rt.readiness();
    EXPECT_FALSE(r.ready);
    ASSERT_EQ(r.failed_devices.size(), 2U);
    for (const auto& failed : r.failed_devices) {
        EXPECT_NE(failed.reason.find("needs a Linux build"), std::string::npos) << failed.reason;
    }

    anolis_provider_bread::runtime::reset();
}
#endif

// A start-up that throws (here the mock bus refuses to open) leaves the
// provider up and not ready with the reason, as an unmet host requirement
// does, instead of escaping into the run-loop and exiting
// (anolishq/anolis-provider-bread#168).
TEST(BreadProviderRuntimeTest, AFailedStartUpLeavesTheProviderUpAndNotReady) {
    auto config = make_mock_config();
    config.retry_count = -1;  // fails the session's open-time validation

    anolis_provider_bread::runtime::reset();
    ASSERT_NO_THROW(anolis_provider_bread::runtime::initialize(config, std::chrono::milliseconds{10000}));
    const anolis_provider_bread::BreadProviderRuntime rt;

    EXPECT_TRUE(rt.list_device_ids().empty());
    EXPECT_EQ(anolis_provider_bread::runtime::session(), nullptr);
    const auto state = anolis_provider_bread::runtime::snapshot();
    EXPECT_FALSE(state.ready);
    EXPECT_EQ(state.startup_message.rfind("start-up failed: failed to open mock CRUMBS bus", 0), 0u)
        << state.startup_message;
    ASSERT_EQ(state.missing_expected_ids.size(), 2u);
}

// #195: startup drives each device's outputs to safe values, the sequence the
// bioreactor's safety.safe_state hooks use. The canned devices start with
// outputs on: a DCMT driving both motors, an RLHT with relay 1 energized.
namespace {

const anolis::deviceprovider::v1::Value* find_signal(const anolis::provider_sdk::AdapterReadResult& read,
                                                     const std::string& id) {
    for (const auto& value : read.values) {
        if (value.signal_id() == id) {
            return &value.value();
        }
    }
    return nullptr;
}

std::string metric(const anolis::provider_sdk::DeviceHealthExtra& health, const std::string& key) {
    const auto it = health.metrics.find(key);
    return it == health.metrics.end() ? "(absent)" : it->second;
}

}  // namespace

TEST(BreadProviderRuntimeTest, StartupLeavesTheMotorsStopped) {
    auto rt = make_ready_runtime();
    const auto read = rt.read("dcmt0", {"mode", "motor1_value", "motor2_value"});
    ASSERT_TRUE(read.ok) << read.error_message;
    ASSERT_NE(find_signal(read, "mode"), nullptr);
    EXPECT_EQ(find_signal(read, "mode")->string_value(), "open_loop");
    EXPECT_EQ(find_signal(read, "motor1_value")->int64_value(), 0);
    EXPECT_EQ(find_signal(read, "motor2_value")->int64_value(), 0);
}

TEST(BreadProviderRuntimeTest, StartupLeavesTheHeaterRelaysOff) {
    auto rt = make_ready_runtime();
    const auto read = rt.read("rlht0", {"mode", "relay1_on", "relay2_on", "setpoint1_c", "setpoint2_c"});
    ASSERT_TRUE(read.ok) << read.error_message;
    ASSERT_NE(find_signal(read, "mode"), nullptr);
    EXPECT_EQ(find_signal(read, "mode")->string_value(), "open_loop");
    EXPECT_FALSE(find_signal(read, "relay1_on")->bool_value());
    EXPECT_FALSE(find_signal(read, "relay2_on")->bool_value());
    EXPECT_DOUBLE_EQ(find_signal(read, "setpoint1_c")->double_value(), 0.0);
    EXPECT_DOUBLE_EQ(find_signal(read, "setpoint2_c")->double_value(), 0.0);
}

TEST(BreadProviderRuntimeTest, HealthSaysTheSafeOutputsWereSet) {
    const auto rt = make_ready_runtime();
    EXPECT_EQ(metric(rt.device_health("dcmt0"), "safe_outputs"), "set");
    EXPECT_EQ(metric(rt.device_health("rlht0"), "safe_outputs"), "set");
    EXPECT_FALSE(rt.device_health("dcmt0").state.has_value());
}

TEST(BreadProviderRuntimeTest, ASafeOutputThatCannotBeSetIsAFaultInHealth) {
    // Every bus operation NAKs, and in mock mode the safe writes are the first.
    anolis_provider_bread::runtime::reset();
    auto config = make_mock_config();
    config.bus_path = "mock://unit-test?nak_every=1";
    anolis_provider_bread::runtime::initialize(config);
    const anolis_provider_bread::BreadProviderRuntime rt;

    const auto health = rt.device_health("dcmt0");
    EXPECT_EQ(metric(health, "safe_outputs").rfind("not set: ", 0), 0u) << metric(health, "safe_outputs");
    ASSERT_TRUE(health.state.has_value());
    EXPECT_EQ(*health.state, adpp::DeviceHealth::STATE_FAULT);
    ASSERT_TRUE(health.message.has_value());
    EXPECT_NE(health.message->find("safe outputs not set"), std::string::npos) << *health.message;
    EXPECT_TRUE(anolis_provider_bread::runtime::snapshot().ready);  // still up, and says why
}

TEST(BreadProviderRuntimeTest, LeaveKeepsTheOutputsAsTheyWere) {
    anolis_provider_bread::runtime::reset();
    auto config = make_mock_config();
    config.outputs_on_startup = anolis_provider_bread::OutputsOnStartup::Leave;
    anolis_provider_bread::runtime::initialize(config);
    auto rt = anolis_provider_bread::BreadProviderRuntime{};

    const auto dcmt = rt.read("dcmt0", {"motor1_value"});
    ASSERT_TRUE(dcmt.ok) << dcmt.error_message;
    EXPECT_EQ(find_signal(dcmt, "motor1_value")->int64_value(), 100);
    const auto rlht = rt.read("rlht0", {"relay1_on"});
    ASSERT_TRUE(rlht.ok) << rlht.error_message;
    EXPECT_TRUE(find_signal(rlht, "relay1_on")->bool_value());
    EXPECT_EQ(metric(rt.device_health("dcmt0"), "safe_outputs"), "left");
    EXPECT_FALSE(rt.device_health("dcmt0").state.has_value());
}

namespace {

// Starts dcmt0's motors, then fails one operation on it, so the next
// successful one marks it recovered, as after a reboot or a power cut.
void run_the_motors_then_lose_contact(anolis_provider_bread::BreadProviderRuntime& rt) {
    anolis::provider_sdk::ValueMap args;
    args["motor1_pwm"] = anolis_provider_bread::make_int64_val(80);
    args["motor2_pwm"] = anolis_provider_bread::make_int64_val(80);
    const auto started = rt.call("dcmt0", 1u, args);  // set_open_loop
    ASSERT_TRUE(started.ok) << started.error_message;
    anolis_provider_bread::crumbs::RawFrame frame;
    ASSERT_FALSE(anolis_provider_bread::runtime::session()->query_read(0x09, 0x7E, frame));
}

}  // namespace

TEST(BreadProviderRuntimeTest, ADeviceThatRecoversIsDrivenSafeAgain) {
    auto rt = make_ready_runtime();
    run_the_motors_then_lose_contact(rt);

    const ClogCapture log;
    ASSERT_TRUE(rt.read("dcmt0", {}).ok);  // the recovery
    const auto after = rt.read("dcmt0", {"motor1_value", "motor2_value"});
    ASSERT_TRUE(after.ok) << after.error_message;
    EXPECT_EQ(find_signal(after, "motor1_value")->int64_value(), 0);
    EXPECT_EQ(find_signal(after, "motor2_value")->int64_value(), 0);
    EXPECT_NE(log.text().find("dcmt0: outputs set safe after recovery"), std::string::npos) << log.text();
    EXPECT_EQ(metric(rt.device_health("dcmt0"), "safe_outputs"), "set");
}

// #306: a recovery drives the outputs safe with confirmed SETs, which a
// lease's feed split too: the device was left in FAULT, "safe outputs not set".
TEST(BreadProviderRuntimeTest, AKeepaliveFeedNeverSplitsARecoverysSafeOutputs) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 4;  // dcmt0: fed every 1 ms
    config.devices[1].command_watchdog_lease = true;
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
    anolis_provider_bread::BreadProviderRuntime rt;

    const ClogCapture quiet;
    int recovered = 0;
    std::string not_set;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds{1000};
    while (std::chrono::steady_clock::now() < until && not_set.empty()) {
        anolis_provider_bread::crumbs::RawFrame frame;
        ASSERT_FALSE(anolis_provider_bread::runtime::session()->query_read(0x09, 0x7E, frame));
        ASSERT_TRUE(rt.read("dcmt0", {}).ok);  // the recovery
        ++recovered;
        const std::string outputs = metric(rt.device_health("dcmt0"), "safe_outputs");
        if (outputs != "set") {
            not_set = outputs;
        }
    }
    EXPECT_EQ(not_set, "") << "at recovery " << recovered;

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, LeaveDoesNotTouchADeviceThatRecovers) {
    anolis_provider_bread::runtime::reset();
    auto config = make_mock_config();
    config.outputs_on_startup = anolis_provider_bread::OutputsOnStartup::Leave;
    anolis_provider_bread::runtime::initialize(config);
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    run_the_motors_then_lose_contact(rt);

    ASSERT_TRUE(rt.read("dcmt0", {}).ok);  // the recovery
    const auto after = rt.read("dcmt0", {"motor1_value"});
    ASSERT_TRUE(after.ok) << after.error_message;
    EXPECT_EQ(find_signal(after, "motor1_value")->int64_value(), 80);
}

// ---- #199: when the cached watchdog reading is and is not refreshed ----

namespace {

// dcmt0 with a 5000 ms watchdog, on a mock bus whose ops `drop_after` onward
// fail for `drop_for` ops (anolis-provider-sdk FaultInjectingI2cBus).
void initialize_with_dropout(int drop_after, int drop_for) {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;
    config.bus_path =
        "mock://unit-test?drop_after=" + std::to_string(drop_after) + "&drop_for=" + std::to_string(drop_for);
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
}

void initialize_with_dcmt_watchdog() {
    auto config = make_mock_config();
    config.devices[1].command_watchdog_ms = 5000;
    anolis_provider_bread::runtime::reset();
    anolis_provider_bread::runtime::initialize(config);
}

uint64_t ops_on(uint8_t address) {
    const auto stats = anolis_provider_bread::runtime::session()->stats_for(address);
    return stats.ok + stats.failed + stats.rejected;
}

}  // namespace

TEST(BreadProviderRuntimeTest, AFailedReadAddsNoStatusQuery) {
    // On a dark bus each status query blocks, so a read that failed must not be
    // followed by one, whatever the reading's age. Find a dropout that leaves
    // startup intact and covers the next two reads.
    int chosen = -1;
    for (int d = 0; d < 200 && chosen < 0; ++d) {
        initialize_with_dropout(d, 12);
        anolis_provider_bread::BreadProviderRuntime rt;
        if (rt.device_health("dcmt0").metrics.count("watchdog_armed") != 0 && !rt.read("dcmt0", {}).ok) {
            chosen = d;
        }
    }
    ASSERT_GE(chosen, 0) << "no dropout window failed the first read";
    initialize_with_dropout(chosen, 12);
    anolis_provider_bread::BreadProviderRuntime rt;

    // A fresh reading: a failed read makes no refresh either way. Its cost is the baseline.
    auto before = ops_on(0x09);
    ASSERT_FALSE(rt.read("dcmt0", {}).ok);
    const auto baseline = ops_on(0x09) - before;

    // A stale reading: a successful read would refresh it, a failed one must not.
    age_watchdog_reading("dcmt0", std::chrono::seconds{6});
    before = ops_on(0x09);
    ASSERT_FALSE(rt.read("dcmt0", {}).ok);
    EXPECT_EQ(ops_on(0x09) - before, baseline) << "a failed read was followed by a status query";
    EXPECT_GE(status_age_ms(rt.device_health("dcmt0")), 6000) << "the last reading is kept";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, AReadThatRecoversTheDeviceRefreshesAFreshReading) {
    // A device that recovered may have rebooted, so the reading predates the
    // outage however young it is.
    initialize_with_dcmt_watchdog();
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    run_the_motors_then_lose_contact(rt);
    age_watchdog_reading("dcmt0", std::chrono::seconds{1});

    ASSERT_TRUE(rt.read("dcmt0", {}).ok);  // the recovery
    EXPECT_LT(status_age_ms(rt.device_health("dcmt0")), 1000) << "the recovery did not refresh the reading";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, ACallThatRecoversTheDeviceRefreshesAFreshReading) {
    initialize_with_dcmt_watchdog();
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    run_the_motors_then_lose_contact(rt);
    age_watchdog_reading("dcmt0", std::chrono::seconds{1});

    anolis::provider_sdk::ValueMap args;
    args["motor1_pwm"] = anolis_provider_bread::make_int64_val(0);
    args["motor2_pwm"] = anolis_provider_bread::make_int64_val(0);
    const auto stopped = rt.call("dcmt0", 1u, args);  // set_open_loop: the recovery
    ASSERT_TRUE(stopped.ok) << stopped.error_message;
    EXPECT_LT(status_age_ms(rt.device_health("dcmt0")), 1000) << "the recovery did not refresh the reading";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, ACallThatIsNotAClearLeavesAFreshReading) {
    initialize_with_dcmt_watchdog();
    auto rt = anolis_provider_bread::BreadProviderRuntime{};
    age_watchdog_reading("dcmt0", std::chrono::seconds{1});

    anolis::provider_sdk::ValueMap args;
    args["motor1_pwm"] = anolis_provider_bread::make_int64_val(0);
    args["motor2_pwm"] = anolis_provider_bread::make_int64_val(0);
    ASSERT_TRUE(rt.call("dcmt0", 1u, args).ok);  // set_open_loop
    EXPECT_GE(status_age_ms(rt.device_health("dcmt0")), 1000) << "a call that is not a clear read the status back";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, AFirstGoodReadFillsAReadingStartupCouldNotTake) {
    // Find a dropout that leaves startup without a reading (it fails the arm, so
    // the startup status read is skipped) but nothing a later read needs. A
    // failed operation always leaves the device to recover, so the first good
    // read refreshes as a recovery; the "no reading yet" condition alone is not
    // reached this way.
    int chosen = -1;
    for (int d = 0; d < 200 && chosen < 0; ++d) {
        initialize_with_dropout(d, 3);
        const anolis_provider_bread::BreadProviderRuntime rt;
        if (anolis_provider_bread::runtime::snapshot().devices.size() == 2 &&
            rt.device_health("dcmt0").metrics.count("watchdog_armed") == 0) {
            chosen = d;
        }
    }
    ASSERT_GE(chosen, 0) << "no dropout window failed only the startup status read";
    initialize_with_dropout(chosen, 3);
    anolis_provider_bread::BreadProviderRuntime rt;
    ASSERT_EQ(rt.device_health("dcmt0").metrics.count("watchdog_armed"), 0U);

    bool read_ok = false;
    for (int i = 0; i < 10 && !read_ok; ++i) {
        read_ok = rt.read("dcmt0", {}).ok;
    }
    ASSERT_TRUE(read_ok);
    EXPECT_EQ(rt.device_health("dcmt0").metrics.count("watchdog_armed"), 1U) << "no reading after a good read";

    anolis_provider_bread::runtime::reset();
}

TEST(BreadProviderRuntimeTest, AClearWhoseReadBackFailsFailsAndKeepsTheLastReading) {
    // anolis-provider-sdk docs/metrics.md: "If the read-back fails, the call
    // fails and the cache keeps its last reading." Find a dropout that lets the
    // clear through and fails the read-back.
    int chosen = -1;
    for (int d = 0; d < 200 && chosen < 0; ++d) {
        initialize_with_dropout(d, 12);
        anolis_provider_bread::BreadProviderRuntime rt;
        const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
        if (!clear || rt.device_health("dcmt0").metrics.count("watchdog_armed") == 0) {
            continue;
        }
        const auto result = rt.call("dcmt0", *clear, {});
        if (!result.ok && result.error_message.find("reading the watchdog status back failed") != std::string::npos) {
            chosen = d;
        }
    }
    ASSERT_GE(chosen, 0) << "no dropout window failed only the read-back";
    initialize_with_dropout(chosen, 12);
    anolis_provider_bread::BreadProviderRuntime rt;
    age_watchdog_reading("dcmt0", std::chrono::seconds{60});
    const auto clear = rt.resolve_function_id("dcmt0", "clear_watchdog_trip");
    ASSERT_TRUE(clear.has_value());

    const auto result = rt.call("dcmt0", *clear, {});
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, adpp::Status::CODE_UNAVAILABLE);
    const auto health = rt.device_health("dcmt0");
    EXPECT_GE(status_age_ms(health), 60000) << "a failed read-back replaced the cached reading";
    EXPECT_EQ(health.metrics.at("watchdog_armed"), "true");

    anolis_provider_bread::runtime::reset();
}
