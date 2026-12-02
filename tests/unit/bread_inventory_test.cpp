#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "devices/common/inventory.hpp"

extern "C" {
#include <bread/bread_caps.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
#include <crumbs_version.h>
}

namespace anolis_provider_bread::inventory {
namespace {

ProviderConfig make_base_config() {
    ProviderConfig config;
    config.provider_name = "bread-lab";
    config.bus_path = "/dev/i2c-1";
    return config;
}

TEST(BreadInventoryTest, VersionCompatibilityUsesBreadContractRules) {
    ModuleVersion compatible;
    compatible.crumbs_version = CRUMBS_VERSION;
    compatible.module_major = RLHT_MODULE_VER_MAJOR;
    compatible.module_minor = RLHT_MODULE_VER_MINOR;
    compatible.module_patch = RLHT_MODULE_VER_PATCH;

    std::string detail;
    EXPECT_EQ(evaluate_version_compatibility(RLHT_TYPE_ID, compatible, &detail), ProbeStatus::Supported);
    EXPECT_EQ(detail, "compatible");

    ModuleVersion bad_major = compatible;
    bad_major.module_major = 9;
    EXPECT_EQ(evaluate_version_compatibility(DCMT_TYPE_ID, bad_major, &detail), ProbeStatus::IncompatibleModuleMajor);

    ModuleVersion bad_crumbs = compatible;
    bad_crumbs.crumbs_version = 1;
    EXPECT_EQ(evaluate_version_compatibility(RLHT_TYPE_ID, bad_crumbs, &detail),
              ProbeStatus::IncompatibleCrumbsVersion);

    EXPECT_EQ(evaluate_version_compatibility(0x55u, compatible, &detail), ProbeStatus::UnsupportedType);
}

TEST(BreadInventoryTest, DiscoveryInventoryAssignsStableGeneratedIdsByTypeAndAddress) {
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Scan;

    std::vector<ProbeRecord> probes = {
        ProbeRecord{0x09,
                    DCMT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Dcmt),
                    "ok"},
        ProbeRecord{0x08,
                    RLHT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Rlht),
                    "ok"},
        ProbeRecord{0x0A,
                    RLHT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Rlht),
                    "ok"},
    };

    const InventoryBuildResult result = build_inventory_from_probes(config, probes, InventorySource::Discovered);
    ASSERT_EQ(result.supported_devices.size(), 3U);
    EXPECT_TRUE(result.unsupported_probes.empty());
    EXPECT_TRUE(result.missing_expected_ids.empty());

    EXPECT_EQ(result.supported_devices[0].descriptor.device_id(), "rlht0");
    EXPECT_EQ(result.supported_devices[1].descriptor.device_id(), "dcmt0");
    EXPECT_EQ(result.supported_devices[2].descriptor.device_id(), "rlht1");
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().at("inventory"), "discovered");
    // One opaque claim per device, in the SDK's canonical form; the old
    // ownership tags are gone (anolis#318).
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().at("anolis.claim"), "i2c:/dev/i2c-1:0x08");
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().count("hw.bus_path"), 0U);
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().count("hw.i2c_address"), 0U);
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().count("bus_path"), 0U);
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().count("i2c_address"), 0U);
}

// bread#225: the runtime compares claim keys as exact strings, so a bus named
// through a symlink also publishes the key for the path it resolves to, and two
// providers naming one adapter differently collide.
std::string claim_of_one_rlht(const std::string &bus_path) {
    ProviderConfig config = make_base_config();
    config.bus_path = bus_path;
    config.discovery_mode = DiscoveryMode::Scan;
    const std::vector<ProbeRecord> probes = {ProbeRecord{0x08,
                                                         RLHT_TYPE_ID,
                                                         ProbeStatus::Supported,
                                                         {CRUMBS_VERSION, 1, 0, 0},
                                                         make_seeded_capability_profile(DeviceType::Rlht),
                                                         "ok"}};
    const InventoryBuildResult result = build_inventory_from_probes(config, probes, InventorySource::Discovered);
    EXPECT_EQ(result.supported_devices.size(), 1U);
    return result.supported_devices.empty() ? std::string{}
                                            : result.supported_devices[0].descriptor.tags().at("anolis.claim");
}

TEST(BreadInventoryTest, ASymlinkedBusPublishesTheConfiguredAndTheResolvedClaim) {
#ifdef _WIN32
    GTEST_SKIP() << "symlinked I2C bus paths are a Linux case; Windows needs a privilege to make a symlink";
#else
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
                         ("bread-claim-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(dir);
    const fs::path node = dir / "i2c-7";
    std::ofstream(node).put('\0');
    const fs::path link = dir / "bread-bus";
    fs::remove(link);
    fs::create_symlink(node, link);

    const std::string claim = claim_of_one_rlht(link.string());
    EXPECT_EQ(claim, "i2c:" + link.string() + ":0x08 i2c:" + fs::canonical(node).string() + ":0x08");

    fs::remove_all(dir);
#endif
}

TEST(BreadInventoryTest, AMockBusPublishesOneClaim) {
    EXPECT_EQ(claim_of_one_rlht("mock://bench"), "i2c:mock://bench:0x08");
}

TEST(BreadInventoryTest, ManualInventoryPreservesConfiguredIdentityAndTracksMissingExpected) {
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Manual;
    config.manual_addresses = {0x08, 0x09};
    config.devices = {
        DeviceSpec{"reactor-left", DeviceType::Rlht, "Left Heater", 0x08},
        DeviceSpec{"drive-main", DeviceType::Dcmt, "Main Drive", 0x09},
    };

    std::vector<ProbeRecord> probes = {
        ProbeRecord{0x08,
                    RLHT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Rlht),
                    "ok"},
    };

    const InventoryBuildResult result = build_inventory_from_probes(config, probes, InventorySource::Manual);
    ASSERT_EQ(result.supported_devices.size(), 1U);
    EXPECT_EQ(result.supported_devices[0].descriptor.device_id(), "reactor-left");
    EXPECT_EQ(result.supported_devices[0].descriptor.label(), "Left Heater");
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().at("expected"), "true");
    ASSERT_EQ(result.missing_expected_ids.size(), 1U);
    EXPECT_EQ(result.missing_expected_ids[0], "drive-main");
}

TEST(BreadInventoryTest, MatchedConfigCarriesTheCommandWatchdogIntoInventory) {
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Manual;
    config.manual_addresses = {0x14, 0x15};
    DeviceSpec configured{"drive-main", DeviceType::Dcmt, "Main Drive", 0x14};
    configured.command_watchdog_ms = 5000;
    configured.command_watchdog_lease = true;
    config.devices = {configured};

    std::vector<ProbeRecord> probes = {
        ProbeRecord{0x14,
                    DCMT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Dcmt),
                    "ok"},
        // Unmatched probe at 0x15: no config entry, watchdog stays 0.
        ProbeRecord{0x15,
                    DCMT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 0, 0},
                    make_seeded_capability_profile(DeviceType::Dcmt),
                    "ok"},
    };

    const InventoryBuildResult result = build_inventory_from_probes(config, probes, InventorySource::Manual);
    ASSERT_EQ(result.supported_devices.size(), 2U);
    for (const auto &device : result.supported_devices) {
        if (device.descriptor.device_id() == "drive-main") {
            EXPECT_EQ(device.command_watchdog_ms, 5000);
            EXPECT_TRUE(device.command_watchdog_lease);
        } else {
            EXPECT_EQ(device.command_watchdog_ms, 0);
            EXPECT_FALSE(device.command_watchdog_lease);
        }
    }
}

TEST(BreadInventoryTest, ReportedModuleVersionComesFromTheProbeNeverFromSeeding) {
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Manual;
    config.manual_addresses = {0x08};
    config.devices = {DeviceSpec{"rlht0", DeviceType::Rlht, "Left Heater", 0x08}};

    const std::vector<ProbeRecord> probes = {
        ProbeRecord{0x08,
                    RLHT_TYPE_ID,
                    ProbeStatus::Supported,
                    {CRUMBS_VERSION, 1, 2, 3},
                    make_seeded_capability_profile(DeviceType::Rlht),
                    "probed"},
    };
    const InventoryBuildResult probed = build_inventory_from_probes(config, probes, InventorySource::Manual);
    ASSERT_EQ(probed.supported_devices.size(), 1U);
    std::map<std::string, std::string> probed_metrics;
    add_module_version_metric(probed.supported_devices[0], probed_metrics);
    EXPECT_EQ(probed_metrics, (std::map<std::string, std::string>{{"module_version", "1.2.3"}}));

    // A seeded version is this build's expectation, not a device reply.
    const std::vector<InventoryDevice> seeded = build_seed_inventory(config);
    ASSERT_EQ(seeded.size(), 1U);
    std::map<std::string, std::string> seeded_metrics;
    add_module_version_metric(seeded[0], seeded_metrics);
    EXPECT_TRUE(seeded_metrics.empty());
}

TEST(BreadInventoryTest, BaselineFallbackCapsGateDcmtFunctionsAndTypeMismatchIsUnsupported) {
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Manual;
    config.manual_addresses = {0x08};
    config.devices = {
        DeviceSpec{"heater0", DeviceType::Rlht, "Heater", 0x08},
    };

    ProbeRecord dcmt_baseline;
    dcmt_baseline.address = 0x09;
    dcmt_baseline.type_id = DCMT_TYPE_ID;
    dcmt_baseline.status = ProbeStatus::Supported;
    dcmt_baseline.version = {CRUMBS_VERSION, 1, 0, 0};
    dcmt_baseline.capability_profile = make_baseline_capability_profile(DeviceType::Dcmt);
    dcmt_baseline.detail = "caps fallback";

    ProbeRecord mismatch;
    mismatch.address = 0x08;
    mismatch.type_id = DCMT_TYPE_ID;
    mismatch.status = ProbeStatus::Supported;
    mismatch.version = {CRUMBS_VERSION, 1, 0, 0};
    mismatch.capability_profile = make_seeded_capability_profile(DeviceType::Dcmt);
    mismatch.detail = "wrong type";

    const InventoryBuildResult result =
        build_inventory_from_probes(config, {dcmt_baseline, mismatch}, InventorySource::Manual);

    ASSERT_EQ(result.supported_devices.size(), 1U);
    EXPECT_EQ(result.supported_devices[0].descriptor.device_id(), "dcmt0");
    EXPECT_EQ(result.supported_devices[0].capability_profile.source, CapabilitySource::BaselineFallback);
    EXPECT_EQ(result.supported_devices[0].capabilities.functions_size(), 3);
    EXPECT_TRUE(function_exists(result.supported_devices[0], 1, ""));
    EXPECT_TRUE(function_exists(result.supported_devices[0], 2, ""));
    EXPECT_TRUE(function_exists(result.supported_devices[0], 3, ""));
    EXPECT_FALSE(function_exists(result.supported_devices[0], 4, ""));
    EXPECT_FALSE(function_exists(result.supported_devices[0], 5, ""));

    ASSERT_EQ(result.unsupported_probes.size(), 1U);
    EXPECT_EQ(result.unsupported_probes[0].status, ProbeStatus::TypeMismatch);
    ASSERT_EQ(result.missing_expected_ids.size(), 1U);
    EXPECT_EQ(result.missing_expected_ids[0], "heater0");
}

// Inventory for a single queried device of @p type at 0x10 with @p flags.
InventoryDevice queried_device(DeviceType type, uint32_t flags) {
    ProbeRecord probe;
    probe.address = 0x10;
    probe.type_id = bread_type_id(type);
    probe.status = ProbeStatus::Supported;
    probe.version = {CRUMBS_VERSION, 1, 0, 0};
    probe.capability_profile.schema = BREAD_CAPS_SCHEMA_V1;
    probe.capability_profile.level = 1;
    probe.capability_profile.flags = flags;
    probe.capability_profile.source = CapabilitySource::Queried;
    const InventoryBuildResult result =
        build_inventory_from_probes(make_base_config(), {probe}, InventorySource::Discovered);
    EXPECT_EQ(result.supported_devices.size(), 1U);
    return result.supported_devices.at(0);
}

const anolis::deviceprovider::v1::FunctionSpec *find_function(const InventoryDevice &device, const std::string &name) {
    for (const auto &fn : device.capabilities.functions()) {
        if (fn.name() == name) {
            return &fn;
        }
    }
    return nullptr;
}

std::vector<std::string> allowed_values(const anolis::deviceprovider::v1::ArgSpec &arg) {
    return {arg.allowed_values().begin(), arg.allowed_values().end()};
}

// set_mode's modes are allowed_values, which the runtime publishes and
// enforces (#178, anolishq/anolis#467), not only prose in the description.
TEST(BreadInventoryTest, RlhtSetModeAllowsClosedLoopAndOpenLoop) {
    const InventoryDevice rlht = queried_device(DeviceType::Rlht, RLHT_CAP_BASELINE_FLAGS);
    const auto *set_mode = find_function(rlht, "set_mode");
    ASSERT_NE(set_mode, nullptr);
    ASSERT_EQ(set_mode->args_size(), 1);
    EXPECT_EQ(set_mode->args(0).name(), "mode");
    EXPECT_EQ(allowed_values(set_mode->args(0)), (std::vector<std::string>{"closed_loop", "open_loop"}));
}

// Module major 5: a motor may run a closed loop only where the firmware has
// the loop and that motor's encoder bit is set. set_mode takes one `mode`
// for both motors, the modes both can run; set_motor_modes, offered where a
// motor can close a loop, takes each motor's. Every argument is required.
TEST(BreadInventoryTest, DcmtSetModeAllowsEachMotorsLoops) {
    const std::vector<std::string> open{"open_loop"};
    const std::vector<std::string> all{"open_loop", "closed_position", "closed_speed"};
    const uint32_t loops = DCMT_CAP_CLOSED_LOOP_POSITION | DCMT_CAP_CLOSED_LOOP_SPEED;
    const struct {
        const char *name;
        uint32_t flags;
        std::vector<std::string> both, m1, m2;  // m1/m2 empty: no set_motor_modes
    } cases[] = {
        {"baseline", 0, open, {}, {}},
        {"loops, no encoder", loops, open, {}, {}},
        {"dcmt0 run 1: loops, motor 1's encoder", loops | DCMT_CAP_ENCODER_M1, open, all, open},
        {"both encoders", loops | DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2, all, all, all},
        {"speed only, motor 2's encoder", DCMT_CAP_CLOSED_LOOP_SPEED | DCMT_CAP_ENCODER_M2, open, open,
         std::vector<std::string>{"open_loop", "closed_speed"}},
        {"encoders, no loops", DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2, open, {}, {}},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE(c.name);
        const InventoryDevice dcmt = queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | c.flags);
        const auto *set_mode = find_function(dcmt, "set_mode");
        ASSERT_NE(set_mode, nullptr);
        ASSERT_EQ(set_mode->args_size(), 1);
        EXPECT_EQ(set_mode->args(0).name(), "mode");
        EXPECT_TRUE(set_mode->args(0).required());
        EXPECT_EQ(allowed_values(set_mode->args(0)), c.both);

        const auto *per_motor = find_function(dcmt, "set_motor_modes");
        if (c.m1.empty()) {
            EXPECT_EQ(per_motor, nullptr);
            continue;
        }
        ASSERT_NE(per_motor, nullptr);
        EXPECT_EQ(per_motor->function_id(), 9u);
        EXPECT_EQ(per_motor->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
        ASSERT_EQ(per_motor->args_size(), 2);
        EXPECT_EQ(per_motor->args(0).name(), "motor1_mode");
        EXPECT_EQ(per_motor->args(1).name(), "motor2_mode");
        for (const auto &arg : per_motor->args()) {
            EXPECT_TRUE(arg.required()) << arg.name();
        }
        EXPECT_EQ(allowed_values(per_motor->args(0)), c.m1);
        EXPECT_EQ(allowed_values(per_motor->args(1)), c.m2);
    }
}

// set_speed_ff (10) only where the firmware has feedforward and some motor
// can run the speed loop; CONFIG, six required args with their field widths.
TEST(BreadInventoryTest, DcmtSpeedFfOfferedOnlyWithTheCapAndASpeedLoop) {
    const uint32_t speed_m1 = DCMT_CAP_CLOSED_LOOP_SPEED | DCMT_CAP_ENCODER_M1;
    EXPECT_EQ(find_function(queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | speed_m1), "set_speed_ff"),
              nullptr)
        << "no feedforward cap";
    EXPECT_EQ(find_function(queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_SPEED |
                                                                 DCMT_CAP_SPEED_FEEDFORWARD),
                            "set_speed_ff"),
              nullptr)
        << "no motor can run the speed loop";
    const InventoryDevice dcmt =
        queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | speed_m1 | DCMT_CAP_SPEED_FEEDFORWARD);
    const auto *ff = find_function(dcmt, "set_speed_ff");
    ASSERT_NE(ff, nullptr);
    EXPECT_EQ(ff->function_id(), 10u);
    EXPECT_EQ(ff->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
    ASSERT_EQ(ff->args_size(), 6);
    for (const auto &arg : ff->args()) {
        EXPECT_TRUE(arg.required()) << arg.name();
        EXPECT_TRUE(arg.has_min_uint64()) << arg.name();
        EXPECT_EQ(arg.max_uint64(), arg.name().starts_with("rpm_per_pwm") ? 65535u : 255u) << arg.name();
    }
}

TEST(BreadInventoryTest, ClearWatchdogTripOfferedOnlyWithBothWatchdogCaps) {
    struct Case {
        DeviceType type;
        uint32_t base;
        uint32_t cmd_watchdog;
        uint32_t clear_trip;
        uint32_t function_id;
    };
    const Case cases[] = {
        {DeviceType::Rlht, RLHT_CAP_BASELINE_FLAGS, RLHT_CAP_CMD_WATCHDOG, RLHT_CAP_CLEAR_WATCHDOG_TRIP, 7},
        {DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS, DCMT_CAP_CMD_WATCHDOG, DCMT_CAP_CLEAR_WATCHDOG_TRIP, 6},
    };
    for (const Case &c : cases) {
        SCOPED_TRACE(to_string(c.type));

        const InventoryDevice both = queried_device(c.type, c.base | c.cmd_watchdog | c.clear_trip);
        const auto *fn = find_function(both, "clear_watchdog_trip");
        ASSERT_NE(fn, nullptr);
        EXPECT_EQ(fn->function_id(), c.function_id);
        EXPECT_EQ(fn->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
        EXPECT_EQ(fn->args_size(), 0);

        // Old firmware: watchdog without the latch. SET_WATCHDOG still clears
        // the trip there, so the clear op must not be offered.
        EXPECT_EQ(find_function(queried_device(c.type, c.base | c.cmd_watchdog), "clear_watchdog_trip"), nullptr);
        EXPECT_FALSE(function_exists(queried_device(c.type, c.base | c.cmd_watchdog), c.function_id, ""));
        // The clear bit alone is not enough either.
        EXPECT_EQ(find_function(queried_device(c.type, c.base | c.clear_trip), "clear_watchdog_trip"), nullptr);
    }
}

// #217: set_pid_x1000 on RLHT only with PID tuning and RLHT_CAP_PID_X1000;
// set_pid_x10 stays beside it.
TEST(BreadInventoryTest, RlhtPidX1000OfferedOnlyWithTheX1000Cap) {
    const uint32_t tuning = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_PID_TUNING;
    const InventoryDevice without = queried_device(DeviceType::Rlht, tuning);
    EXPECT_EQ(find_function(without, "set_pid_x1000"), nullptr);
    EXPECT_NE(find_function(without, "set_pid_x10"), nullptr);

    const InventoryDevice with = queried_device(DeviceType::Rlht, tuning | RLHT_CAP_PID_X1000);
    const auto *fn = find_function(with, "set_pid_x1000");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn->function_id(), 9u);
    // CONFIG, as set_pid_x10: the e-stop ladder drives only ACTUATE functions.
    EXPECT_EQ(fn->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
    ASSERT_EQ(fn->args_size(), 6);
    for (const auto &arg : fn->args()) {
        EXPECT_TRUE(arg.required()) << arg.name();
        EXPECT_TRUE(arg.has_min_uint64()) << arg.name();
        EXPECT_EQ(arg.min_uint64(), 0u) << arg.name();
        EXPECT_EQ(arg.max_uint64(), 65535u) << arg.name();
    }
    EXPECT_NE(find_function(with, "set_pid_x10"), nullptr);
}

// #217: set_pid_pct_x100 (10) on RLHT only with RLHT_CAP_PID_PERCENT; the
// ms-gain functions stay beside it, and their descriptions name ms units.
TEST(BreadInventoryTest, RlhtPidPctOfferedOnlyWithThePercentCap) {
    const uint32_t tuning = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_PID_TUNING | RLHT_CAP_PID_X1000;
    const InventoryDevice without = queried_device(DeviceType::Rlht, tuning);
    EXPECT_EQ(find_function(without, "set_pid_pct_x100"), nullptr);

    const InventoryDevice with = queried_device(DeviceType::Rlht, tuning | RLHT_CAP_PID_PERCENT);
    const auto *fn = find_function(with, "set_pid_pct_x100");
    ASSERT_NE(fn, nullptr);
    EXPECT_EQ(fn->function_id(), 10u);
    EXPECT_EQ(fn->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
    ASSERT_EQ(fn->args_size(), 6);
    const char *names[] = {"kp1_x100", "ki1_x100", "kd1_x100", "kp2_x100", "ki2_x100", "kd2_x100"};
    for (int i = 0; i < 6; ++i) {
        const auto &arg = fn->args(i);
        EXPECT_EQ(arg.name(), names[i]);
        EXPECT_TRUE(arg.required()) << arg.name();
        EXPECT_EQ(arg.min_uint64(), 0u) << arg.name();
        EXPECT_EQ(arg.max_uint64(), 65535u) << arg.name();
    }
    EXPECT_NE(find_function(with, "set_pid_x1000"), nullptr);
    EXPECT_NE(find_function(with, "set_pid_x1000")->description().find("ms"), std::string::npos);
    EXPECT_NE(find_function(with, "set_pid_x10")->description().find("ms"), std::string::npos);
    EXPECT_NE(fn->description().find("percent of the relay period"), std::string::npos);
}

// #217: the input signals only on DCMT firmware advertising DCMT_CAP_INPUTS.
TEST(BreadInventoryTest, DcmtInputSignalsOfferedOnlyWithTheInputsCap) {
    const auto signals_of = [](const InventoryDevice &device) {
        std::vector<std::string> ids;
        for (const auto &signal : device.capabilities.signals()) {
            if (signal.signal_id().starts_with("input_")) {
                ids.push_back(signal.signal_id());
            }
        }
        return ids;
    };
    const InventoryDevice without = queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS);
    EXPECT_TRUE(signals_of(without).empty());
    const InventoryDevice with = queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_INPUTS);
    EXPECT_EQ(signals_of(with),
              (std::vector<std::string>{"input_p1a", "input_p1b", "input_p2a", "input_p2b", "input_adc_bits"}));
}

// #217: clear_faults and the faults signal only where the firmware
// advertises latched faults (contracts 0.11).
TEST(BreadInventoryTest, FaultsOfferedOnlyWithTheFaultsCap) {
    const struct {
        DeviceType type;
        uint32_t base;
        uint32_t faults;
    } cases[] = {
        {DeviceType::Rlht, RLHT_CAP_BASELINE_FLAGS, RLHT_CAP_FAULTS},
        {DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS, DCMT_CAP_FAULTS},
    };
    const auto has_signal = [](const InventoryDevice &device, const std::string &id) {
        for (const auto &signal : device.capabilities.signals()) {
            if (signal.signal_id() == id) {
                return true;
            }
        }
        return false;
    };
    for (const auto &c : cases) {
        SCOPED_TRACE(to_string(c.type));
        const InventoryDevice with = queried_device(c.type, c.base | c.faults);
        const auto *fn = find_function(with, "clear_faults");
        ASSERT_NE(fn, nullptr);
        EXPECT_EQ(fn->function_id(), 8u);
        EXPECT_EQ(fn->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);
        EXPECT_EQ(fn->args_size(), 0);
        EXPECT_TRUE(has_signal(with, "faults"));

        const InventoryDevice without = queried_device(c.type, c.base);
        EXPECT_EQ(find_function(without, "clear_faults"), nullptr);
        EXPECT_FALSE(has_signal(without, "faults"));
    }
}

// Module major 4: set_setpoint always takes a required `loop`, listing the
// loops the firmware advertises, and its targets are bounded for the widest.
TEST(BreadInventoryTest, SetSetpointLoopIsRequiredAndListsTheAdvertisedLoops) {
    const auto arg_of = [](const InventoryDevice &device,
                           const std::string &name) -> const anolis::deviceprovider::v1::ArgSpec * {
        const auto *fn = find_function(device, "set_setpoint");
        if (fn == nullptr) {
            return nullptr;
        }
        for (const auto &arg : fn->args()) {
            if (arg.name() == name) {
                return &arg;
            }
        }
        return nullptr;
    };
    const struct {
        uint32_t flags;
        std::vector<std::string> loops;
        int64_t max;
    } cases[] = {
        {DCMT_CAP_CLOSED_LOOP_POSITION, {"position"}, DCMT_POSITION_TARGET_MAX},
        {DCMT_CAP_CLOSED_LOOP_SPEED, {"speed"}, DCMT_SPEED_TARGET_MAX},
        {DCMT_CAP_CLOSED_LOOP_POSITION | DCMT_CAP_CLOSED_LOOP_SPEED, {"position", "speed"}, DCMT_POSITION_TARGET_MAX},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE(c.flags);
        const InventoryDevice device =
            queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_ENCODER_M1 | c.flags);
        const auto *loop = arg_of(device, "loop");
        ASSERT_NE(loop, nullptr);
        EXPECT_TRUE(loop->required());
        EXPECT_EQ(allowed_values(*loop), c.loops);
        for (const char *name : {"motor1_target", "motor2_target"}) {
            const auto *target = arg_of(device, name);
            ASSERT_NE(target, nullptr) << name;
            EXPECT_EQ(target->min_int64(), -c.max) << name;
            EXPECT_EQ(target->max_int64(), c.max) << name;
        }
    }
    EXPECT_EQ(find_function(queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS), "set_setpoint"), nullptr);
    // Module major 5: the loops without an encoder bit offer no motor a loop,
    // so neither the setpoint nor the tuning functions.
    const InventoryDevice no_encoder =
        queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_POSITION |
                                             DCMT_CAP_CLOSED_LOOP_SPEED | DCMT_CAP_PID_TUNING);
    for (const char *name : {"set_setpoint", "set_pid_x1000", "set_speed_pid_x1000"}) {
        EXPECT_EQ(find_function(no_encoder, name), nullptr) << name;
    }
}

TEST(BreadInventoryTest, DcmtSpeedPidOfferedOnlyWithClosedLoopSpeedCap) {
    const uint32_t base =
        DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_POSITION | DCMT_CAP_PID_TUNING | DCMT_CAP_ENCODER_M1;

    const InventoryDevice position_only = queried_device(DeviceType::Dcmt, base);
    const auto *position_pid = find_function(position_only, "set_pid_x1000");
    ASSERT_NE(position_pid, nullptr);
    EXPECT_EQ(position_pid->function_id(), 5u);
    ASSERT_EQ(position_pid->args_size(), 6);
    for (const auto &arg : position_pid->args()) {
        EXPECT_NE(arg.name().find("_x1000"), std::string::npos) << arg.name();
        EXPECT_EQ(arg.type(), anolis::deviceprovider::v1::VALUE_TYPE_UINT64);
        EXPECT_EQ(arg.max_uint64(), 65535u);
    }
    EXPECT_EQ(find_function(position_only, "set_speed_pid_x1000"), nullptr);
    EXPECT_FALSE(function_exists(position_only, 7, ""));

    const InventoryDevice with_speed = queried_device(DeviceType::Dcmt, base | DCMT_CAP_CLOSED_LOOP_SPEED);
    const auto *speed_pid = find_function(with_speed, "set_speed_pid_x1000");
    ASSERT_NE(speed_pid, nullptr);
    EXPECT_EQ(speed_pid->function_id(), 7u);
    EXPECT_EQ(speed_pid->args_size(), 6);
    EXPECT_EQ(speed_pid->policy().category(), anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG);

    // Speed without PID tuning offers neither.
    const InventoryDevice no_tuning =
        queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_SPEED);
    EXPECT_EQ(find_function(no_tuning, "set_pid_x1000"), nullptr);
    EXPECT_EQ(find_function(no_tuning, "set_speed_pid_x1000"), nullptr);
}

// A DCMT configured with encoders: false offers no closed-loop control (#179):
// the firmware advertises the loops whether or not encoders are fitted.
TEST(BreadInventoryTest, DcmtWithoutEncodersOffersNoClosedLoopFunctions) {
    const uint32_t full = DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_POSITION | DCMT_CAP_CLOSED_LOOP_SPEED |
                          DCMT_CAP_PID_TUNING | DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2;
    ProviderConfig config = make_base_config();
    config.discovery_mode = DiscoveryMode::Manual;
    config.manual_addresses = {0x14, 0x15};
    DeviceSpec no_encoders{"drive-open", DeviceType::Dcmt, "Open Drive", 0x14};
    no_encoders.encoders = false;
    DeviceSpec fitted{"drive-servo", DeviceType::Dcmt, "Servo Drive", 0x15};
    config.devices = {no_encoders, fitted};

    auto probe_at = [&](int address) {
        ProbeRecord probe;
        probe.address = address;
        probe.type_id = DCMT_TYPE_ID;
        probe.status = ProbeStatus::Supported;
        probe.version = {CRUMBS_VERSION, 1, 0, 0};
        probe.capability_profile.schema = BREAD_CAPS_SCHEMA_V1;
        probe.capability_profile.level = 1;
        probe.capability_profile.flags = full;
        probe.capability_profile.source = CapabilitySource::Queried;
        return probe;
    };
    const InventoryBuildResult result =
        build_inventory_from_probes(config, {probe_at(0x14), probe_at(0x15)}, InventorySource::Manual);
    ASSERT_EQ(result.supported_devices.size(), 2U);

    for (const auto &device : result.supported_devices) {
        const bool open = device.descriptor.device_id() == "drive-open";
        EXPECT_EQ(device.encoders, !open);
        for (const char *name : {"set_setpoint", "set_pid_x1000", "set_speed_pid_x1000"}) {
            EXPECT_EQ(find_function(device, name) == nullptr, open) << device.descriptor.device_id() << " " << name;
        }
        EXPECT_NE(find_function(device, "set_open_loop"), nullptr);
        // #217: the encoder positions only where there are encoders.
        for (const char *signal : {"motor1_position", "motor2_position"}) {
            EXPECT_EQ(signal_exists(device, signal), !open) << device.descriptor.device_id() << " " << signal;
        }
        const auto *set_mode = find_function(device, "set_mode");
        ASSERT_NE(set_mode, nullptr);
        ASSERT_EQ(set_mode->args_size(), 1);
        EXPECT_EQ(allowed_values(set_mode->args(0)),
                  (open ? std::vector<std::string>{"open_loop"}
                        : std::vector<std::string>{"open_loop", "closed_position", "closed_speed"}))
            << device.descriptor.device_id();
        EXPECT_EQ(find_function(device, "set_motor_modes") == nullptr, open) << device.descriptor.device_id();
        // The profile and its tag still report what the firmware advertised.
        EXPECT_EQ(device.capability_profile.flags & DCMT_CAP_CLOSED_LOOP_POSITION, DCMT_CAP_CLOSED_LOOP_POSITION);
    }
    EXPECT_EQ(result.supported_devices[0].descriptor.tags().at("caps_flags"),
              result.supported_devices[1].descriptor.tags().at("caps_flags"));
}

// #217: motorN_position follows DCMT_CAP_ENCODER_MN alone, independent of
// the closed-loop caps, so an open-loop build with one encoder (dcmt0's)
// offers that motor's count only.
TEST(BreadInventoryTest, DcmtPositionSignalsFollowEachEncoderBit) {
    const struct {
        uint32_t bits;
        bool m1, m2;
    } cases[] = {{0, false, false},
                 {DCMT_CAP_ENCODER_M1, true, false},
                 {DCMT_CAP_ENCODER_M2, false, true},
                 {DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2, true, true}};
    for (const auto &c : cases) {
        SCOPED_TRACE(c.bits);
        const InventoryDevice device = queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | c.bits);
        EXPECT_EQ(signal_exists(device, "motor1_position"), c.m1);
        EXPECT_EQ(signal_exists(device, "motor2_position"), c.m2);
    }
    // A signed count: it wraps through negative values.
    const InventoryDevice both =
        queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2);
    for (const auto &signal : both.capabilities.signals()) {
        if (signal.signal_id().ends_with("_position")) {
            EXPECT_EQ(signal.value_type(), anolis::deviceprovider::v1::VALUE_TYPE_INT64) << signal.signal_id();
        }
    }
    // The closed-loop caps alone bring no position.
    const InventoryDevice loops =
        queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS | DCMT_CAP_CLOSED_LOOP_POSITION);
    EXPECT_FALSE(signal_exists(loops, "motor1_position"));
}

TEST(BreadInventoryTest, EstopCountSignalFollowsTheContract) {
    // DCMT module major 2 always carries estop_count; RLHT only with its caps bit.
    EXPECT_TRUE(signal_exists(queried_device(DeviceType::Dcmt, DCMT_CAP_BASELINE_FLAGS), "estop_count"));
    EXPECT_FALSE(signal_exists(queried_device(DeviceType::Rlht, RLHT_CAP_BASELINE_FLAGS), "estop_count"));
    EXPECT_TRUE(
        signal_exists(queried_device(DeviceType::Rlht, RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_ESTOP_COUNT), "estop_count"));
}

}  // namespace
}  // namespace anolis_provider_bread::inventory
