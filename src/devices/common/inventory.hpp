#pragma once

/**
 * @file inventory.hpp
 * @brief Inventory and capability-building helpers for discovered or seeded
 * BREAD devices.
 */

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/types.pb.h"
#include "config/provider_config.hpp"
#include "devices/common/bread_compatibility.hpp"
#include "devices/common/device_type.hpp"

namespace anolis_provider_bread {
// [§5.1] The fixed ADPP provider identity. Used for both Hello.provider_name and
// Device.provider_name so the two can never diverge (which would break the
// {provider_name, device_id} identity). Not config-driven.
inline constexpr const char *kProviderName = "anolis-provider-bread";

// The thermocouples an RLHT heater channel can follow. Slice_RLHT refuses any
// other SET_TC_SELECT value with BREAD_REFUSE_UNDEFINED_VALUE; the contracts
// header defines no constant for it.
inline constexpr uint64_t kRlhtThermocoupleMin = 1;
inline constexpr uint64_t kRlhtThermocoupleMax = 2;
}  // namespace anolis_provider_bread

namespace anolis_provider_bread::inventory {

using Device = anolis::deviceprovider::v1::Device;
using CapabilitySet = anolis::deviceprovider::v1::CapabilitySet;

/**
 * @brief How a device entered the runtime inventory.
 */
enum class InventorySource {
    ConfigSeeded,
    Manual,
    Discovered,
};

/**
 * @brief Origin of the capability flags used to expose a device contract.
 */
enum class CapabilitySource {
    Seeded,
    Queried,
    BaselineFallback,
};

/**
 * @brief Normalized capability metadata for one inventory device.
 */
struct CapabilityProfile {
    uint8_t schema = 0;
    uint8_t level = 0;
    uint32_t flags = 0;
    CapabilitySource source = CapabilitySource::Seeded;
};

/**
 * @brief Raw per-address discovery result captured during probing.
 */
struct ProbeRecord {
    int address = 0;
    uint8_t type_id = 0;
    ProbeStatus status = ProbeStatus::UnsupportedType;
    ModuleVersion version;
    CapabilityProfile capability_profile;
    std::string detail;
};

/**
 * @brief Supported device entry published into the runtime inventory.
 */
struct InventoryDevice {
    Device descriptor;
    CapabilitySet capabilities;
    DeviceType type = DeviceType::Rlht;
    int address = 0;
    InventorySource source = InventorySource::ConfigSeeded;
    bool expected = false;
    ModuleVersion version;
    CapabilityProfile capability_profile;
    // Configured firmware command-watchdog timeout (devices[].command_watchdog_ms);
    // 0 = never arm. Only honored when capability flags advertise support.
    int command_watchdog_ms = 0;
    // devices[].command_watchdog_lease: arm as a commands-only lease when the
    // firmware advertises WATCHDOG_LEASE (#217).
    bool command_watchdog_lease = false;
    // devices[].encoders: false leaves out a DCMT's closed-loop control (#179).
    // capability_profile keeps what the firmware advertised.
    bool encoders = true;
};

/**
 * @brief Inventory assembly output including excluded or missing devices.
 */
struct InventoryBuildResult {
    std::vector<InventoryDevice> supported_devices;
    std::vector<ProbeRecord> unsupported_probes;
    std::vector<std::string> missing_expected_ids;
    // Probe-failure detail per missing-expected id, when the configured
    // address was probed and failed (#104). Absent for devices whose address
    // was never probed at all.
    std::map<std::string, std::string> missing_expected_details;
};

/** @brief Build synthetic probe records for config-seeded no-hardware
 * inventory. */
std::vector<ProbeRecord> build_seed_probes(const ProviderConfig &config);

/**
 * @brief Build supported inventory from probe records and expected config
 * entries.
 */
InventoryBuildResult build_inventory_from_probes(const ProviderConfig &config, const std::vector<ProbeRecord> &probes,
                                                 InventorySource source);

/** @brief Build config-seeded inventory without touching live hardware. */
std::vector<InventoryDevice> build_seed_inventory(const ProviderConfig &config);

/** @brief Return the baseline fallback capability profile for a device type. */
CapabilityProfile make_baseline_capability_profile(DeviceType type);

/** @brief Return the config-seeded capability profile for a device type. */
CapabilityProfile make_seeded_capability_profile(DeviceType type);

/** @brief Convert an inventory source enum to its stable tag/debug string form.
 */
std::string to_string(InventorySource source);

/** @brief Convert a capability source enum to its stable tag/debug string form.
 */
std::string to_string(CapabilitySource source);

/**
 * @brief Add the `module_version` health metric: the contract module version
 * the device reported in its probe version reply, as `major.minor.patch`.
 *
 * This is the bread-crumbs-contracts module version, not a firmware revision:
 * builds with different firmware report the same value, so it is not the
 * SDK's `firmware_version`.
 *
 * Adds nothing for config-seeded inventory: a seeded version is the
 * provider's compile-time expectation, not a value any device reported.
 */
void add_module_version_metric(const InventoryDevice &device, std::map<std::string, std::string> &metrics);

/** @brief Find one device in the inventory by provider-local device ID. */
const InventoryDevice *find_device(const std::vector<InventoryDevice> &devices, const std::string &device_id);

/** @brief Report whether a device exposes the named signal in its capabilities.
 */
bool signal_exists(const InventoryDevice &device, const std::string &signal_id);

/**
 * @brief Report whether a device exposes the requested function selector.
 */
bool function_exists(const InventoryDevice &device, uint32_t function_id, const std::string &function_name);

}  // namespace anolis_provider_bread::inventory
