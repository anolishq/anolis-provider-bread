#include "core/bread_provider_runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "anolis/deviceprovider/v1/health.pb.h"
#include "anolis/deviceprovider/v1/status.pb.h"
#include "anolis/deviceprovider/v1/types.pb.h"
#include "anolis/provider_sdk/host_check.hpp"
#include "anolis/provider_sdk/result.hpp"
#include "config/provider_config.hpp"
#include "core/runtime_state.hpp"
#include "crumbs/session.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/inventory.hpp"
#include "devices/common/safe_outputs.hpp"
#include "devices/common/set_confirm.hpp"
#include "devices/common/watchdog.hpp"
#include "logging/logger.hpp"

#ifndef ANOLIS_PROVIDER_BREAD_VERSION
#define ANOLIS_PROVIDER_BREAD_VERSION "0.0.0"
#endif

namespace anolis_provider_bread {
namespace {

namespace adpp = anolis::deviceprovider::v1;
namespace sdk = anolis::provider_sdk;

// After a successful operation, consume the session's address-recovery signal
// and re-apply per-device session state that a device reboot resets — the
// safe outputs, unless the config says leave (#195), and the firmware command
// watchdog (#112). Covers e-stop wirings that power-cycle the backplane: the
// board reboots disarmed and is re-armed on first contact. Returns whether the
// device had recovered.
bool handle_recovery(crumbs::Session* session, const inventory::InventoryDevice& device, const ProviderConfig& config) {
    if (session == nullptr || !session->take_recovery(static_cast<uint8_t>(device.address))) {
        return false;
    }
    const std::string& id = device.descriptor.device_id();
    logging::info("device " + id + " (" + format_i2c_address(device.address) + ") recovered after I/O failures");
    if (config.outputs_on_startup == OutputsOnStartup::Safe) {
        const safe_outputs::Result result = safe_outputs::drive(*session, device);
        if (result.ok) {
            logging::info("device " + id + ": outputs set safe after recovery");
        } else {
            logging::warning("device " + id + ": safe outputs not set after recovery: " + result.failures);
        }
        runtime::record_safe_outputs(id, safe_outputs::to_metric(result));
    }
    watchdog::arm_if_configured(*session, device, "recovery");
    return true;
}

// How old a device's cached watchdog reading may get before a successful read
// of the device refreshes it. One extra bus round trip per device at most this
// often, and none for a device whose read failed (#199).
constexpr std::chrono::seconds kWatchdogRefreshInterval{5};

// Refresh the cached watchdog status on the I/O path, after a successful
// read or call of the device: when there is no reading, it is older than
// kWatchdogRefreshInterval, or `force` (the device has just recovered, so the
// reading predates the outage). A failed read keeps the last reading, as
// anolis-provider-sdk docs/metrics.md requires. A device that reports itself
// disarmed and untripped is re-armed here (#148); the reading keeps what it
// said, and the next refresh shows the re-arm.
void refresh_watchdog(crumbs::Session& session, const inventory::InventoryDevice& device,
                      const runtime::RuntimeState& state, bool force) {
    if (device.command_watchdog_ms <= 0 || !watchdog::capability_supported(device)) {
        return;
    }
    const std::string& id = device.descriptor.device_id();
    const auto cached = state.watchdog_readings.find(id);
    if (!force && cached != state.watchdog_readings.end() &&
        std::chrono::steady_clock::now() - cached->second.received < kWatchdogRefreshInterval) {
        return;
    }
    watchdog::WatchdogStatus status;
    // After a successful read or call of the device: a side query (#265).
    if (!watchdog::query_status(session, device, status, true)) {
        return;
    }
    runtime::record_watchdog_reading(id, status);
    watchdog::rearm_if_rebooted(session, device, status);
}

// Whether `function_id` is the device's clear_watchdog_trip function.
bool is_clear_watchdog_trip(const inventory::InventoryDevice& device, uint32_t function_id) {
    for (const auto& function : device.capabilities.functions()) {
        if (function.function_id() == function_id) {
            return function.name() == "clear_watchdog_trip";
        }
    }
    return false;
}

// After a successful clear_watchdog_trip, read the status back and cache it
// before answering: health reports the cached reading, so the clear is
// confirmed by what the device says (anolis-provider-sdk docs/metrics.md,
// "Clearing a trip"). A failed read-back fails the call and keeps the last
// reading; a device that still reports the trip fails it and is cached so.
// Only a configured watchdog is cached: health leaves the keys out otherwise.
sdk::AdapterCallResult confirm_trip_cleared(const inventory::InventoryDevice& device) {
    crumbs::Session* session = runtime::session();
    if (session == nullptr) {
        return {false, adpp::Status::CODE_UNAVAILABLE, "trip clear sent, but no session to read the status back"};
    }
    watchdog::WatchdogStatus status;
    const watchdog::ClearReadback readback = watchdog::read_back_clear(*session, device, status);
    if (readback != watchdog::ClearReadback::ReadFailed && device.command_watchdog_ms > 0) {
        runtime::record_watchdog_reading(device.descriptor.device_id(), status);
    }
    switch (readback) {
        case watchdog::ClearReadback::Cleared:
            return {true, adpp::Status::CODE_OK, ""};
        case watchdog::ClearReadback::StillTripped:
            return {false, adpp::Status::CODE_FAILED_PRECONDITION,
                    "trip clear sent, but the device still reports its watchdog tripped"};
        case watchdog::ClearReadback::ReadFailed:
            break;
    }
    return {false, adpp::Status::CODE_UNAVAILABLE,
            "trip clear sent, but reading the watchdog status back failed; the clear may have reached the device"};
}

google::protobuf::Timestamp to_timestamp(const std::chrono::system_clock::time_point& time_point) {
    using namespace std::chrono;
    const auto seconds = time_point_cast<std::chrono::seconds>(time_point);
    const auto nanos = duration_cast<nanoseconds>(time_point - seconds);
    google::protobuf::Timestamp timestamp;
    timestamp.set_seconds(seconds.time_since_epoch().count());
    timestamp.set_nanos(static_cast<int>(nanos.count()));
    return timestamp;
}

}  // namespace

sdk::ProviderMetadata BreadProviderRuntime::metadata() const {
    sdk::ProviderMetadata meta;
    meta.name = "anolis-provider-bread";
    meta.version = ANOLIS_PROVIDER_BREAD_VERSION;
    meta.protocol_version = "v1";
    // The SDK's handle_hello injects transport + max_frame_bytes; supply only
    // bread's extra advertisements (preserves the pre-migration Hello metadata).
    meta.hello_extra["inventory_mode"] = runtime::snapshot().inventory_mode;
    return meta;
}

sdk::ReadinessReport BreadProviderRuntime::readiness() const {
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::ReadinessReport r;
    r.ready = state.ready;
    r.configured_device_count = static_cast<int>(state.config.devices.size());
    for (const auto& device : state.devices) {
        r.successful_device_ids.push_back(device.descriptor.device_id());
    }
    // Expected-but-missing devices remain visible as STATE_UNREACHABLE health.
    // When the address was probed and failed, the reason carries the probe
    // failure so operators see WHY without reading the provider log (#104).
    for (const auto& missing_id : state.missing_expected_ids) {
        const auto detail = state.missing_expected_details.find(missing_id);
        r.failed_devices.push_back({missing_id, "",
                                    detail == state.missing_expected_details.end()
                                        ? "expected device not found during startup"
                                        : detail->second});
    }
    r.startup_policy = "degraded";  // bread serves discovered devices, flags missing-expected
    r.provider_impl = "bread";

    // Preserve bread's WaitReady diagnostics surface (the SDK merges extra_diagnostics).
    // init_time_ms MUST be the real elapsed value (a retired waiver depends on it).
    const auto ready_point = state.ready ? state.ready_at : std::chrono::system_clock::now();
    const auto init_ms = std::chrono::duration_cast<std::chrono::milliseconds>(ready_point - state.started_at).count();
    auto& diag = r.extra_diagnostics;
    diag["init_time_ms"] = std::to_string(init_ms < 0 ? 0 : init_ms);
    diag["ready"] = state.ready ? "true" : "false";
    // "degraded" is the pre-migration semantic: ready but serving a reduced roster.
    // Not-yet-ready is "starting", not "degraded". (The SDK's separate
    // "startup_degraded" key carries the broader missing-expected signal.)
    diag["degraded"] = (state.ready && !state.missing_expected_ids.empty()) ? "true" : "false";
    diag["inventory_mode"] = state.inventory_mode;
    diag["discovery_mode"] = to_string(state.config.discovery_mode);
    diag["bus_path"] = state.config.bus_path;
    diag["query_delay_us"] = std::to_string(state.config.query_delay_us);
    diag["unsupported_probe_count"] = std::to_string(state.unsupported_probe_count);
    diag["missing_expected_count"] = std::to_string(state.missing_expected_ids.size());
    diag["startup_message"] = state.startup_message;
    // Standard host-check keys (executable profile v1 §3): host_check, and
    // host_unmet when something is unmet.
    for (auto& [key, value] : sdk::host_check::readiness_diagnostics(state.host_requirements)) {
        diag[key] = std::move(value);
    }
    return r;
}

sdk::ProviderHealthExtra BreadProviderRuntime::provider_health() const {
    // Not ready means startup could not serve the bus (unmet host requirements
    // or a failed open): say why at the provider level, not only per device.
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::ProviderHealthExtra extra;
    if (!state.ready) {
        extra.state = adpp::ProviderHealth::STATE_DEGRADED;
        extra.message = state.startup_message;
    }
    return extra;
}

sdk::DeviceHealthExtra BreadProviderRuntime::device_health(const std::string& device_id) const {
    // Per-device health (#87): last_seen is the wall-clock time of the last
    // successful CRUMBS operation against the device's address, and the io_*
    // metrics expose the session's cumulative counters — including retries
    // that eventually succeeded, so intermittent bus trouble is visible here
    // instead of hiding behind the retry policy.
    const runtime::RuntimeState state = runtime::snapshot();
    sdk::DeviceHealthExtra extra;
    if (const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id)) {
        extra.metrics["address"] = device->descriptor.address();
        extra.metrics["type_id"] = device->descriptor.type_id();
        // Bread-specific contract module version from the probe, absent for
        // config-seeded inventory (#126). Not the SDK's firmware_version,
        // which is a firmware revision no slice reports yet.
        inventory::add_module_version_metric(*device, extra.metrics);
        extra.metrics["inventory"] = state.inventory_mode;
        // How this device's SET calls are confirmed (#134): from GET_ACK, or
        // unconfirmed on CRUMBS older than 1600. A successful call carries no
        // message to the runtime, so this is where "unconfirmed" shows.
        extra.metrics["set_confirmation"] = to_string(set_confirmation(*device));
        // Whether startup, or the last recovery, set this device's outputs
        // safe (#195). A device it could not set is a FAULT until one does.
        if (const auto safe = state.safe_outputs.find(device_id); safe != state.safe_outputs.end()) {
            extra.metrics["safe_outputs"] = safe->second;
            if (safe->second.rfind("not set", 0) == 0) {
                extra.state = adpp::DeviceHealth::STATE_FAULT;
                extra.message = "safe outputs " + safe->second;
            }
        }
        if (crumbs::Session* session = runtime::session()) {
            const crumbs::AddressStats stats = session->stats_for(static_cast<uint8_t>(device->address));
            extra.metrics["io_ok"] = std::to_string(stats.ok);
            extra.metrics["io_failed"] = std::to_string(stats.failed);
            extra.metrics["io_retried_attempts"] = std::to_string(stats.retried_attempts);
            extra.metrics["io_rejected"] = std::to_string(stats.rejected);
            if (stats.has_success) {
                extra.last_seen = to_timestamp(stats.last_success);
            }
        }
        // The cached watchdog reading and its age, with no bus I/O: the SDK
        // calls this once per device inside one GetHealth, and on a dark bus
        // each status query blocks about 1 s, enough of them to overrun the
        // runtime's response timeout (#199, #238). The reading is refreshed on
        // the I/O path (refresh_watchdog); a failed refresh keeps it, and the
        // age keeps growing. No reading yet leaves the keys out.
        if (const auto reading = state.watchdog_readings.find(device_id); reading != state.watchdog_readings.end()) {
            const watchdog::WatchdogStatus& wd = reading->second.status;
            const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                   reading->second.received);
            extra.metrics["watchdog_armed"] = wd.armed ? "true" : "false";
            // The firmware does not report the lease; this is what was armed.
            extra.metrics["watchdog_lease"] = watchdog::uses_lease(*device) ? "true" : "false";
            extra.metrics["watchdog_timeout_ms"] = std::to_string(wd.timeout_ms);
            extra.metrics["watchdog_tripped"] = wd.tripped ? "true" : "false";
            extra.metrics["watchdog_trip_count"] = std::to_string(wd.trip_count);
            extra.metrics["watchdog_status_age_ms"] = std::to_string(std::max<int64_t>(0, age.count()));
        }
        // No successful contact yet -> last_seen stays unset (never fabricated).
        return extra;
    }
    // Missing-expected devices surface on get_health (readiness() maps them to
    // failed_devices); they are NOT in the live inventory, so branch on the
    // missing-expected set rather than a find_device lookup (which returns null).
    // There has been no contact with a missing device, so last_seen stays unset.
    for (const auto& missing_id : state.missing_expected_ids) {
        if (missing_id == device_id) {
            extra.metrics["inventory"] = state.inventory_mode;
            extra.metrics["missing"] = "true";
            const auto detail = state.missing_expected_details.find(device_id);
            if (detail != state.missing_expected_details.end()) {
                extra.metrics["missing_detail"] = detail->second;
            }
            break;
        }
    }
    return extra;
}

std::vector<std::string> BreadProviderRuntime::list_device_ids() const {
    const runtime::RuntimeState state = runtime::snapshot();
    std::vector<std::string> ids;
    ids.reserve(state.devices.size());
    for (const auto& device : state.devices) {
        ids.push_back(device.descriptor.device_id());
    }
    return ids;
}

bool BreadProviderRuntime::has_device(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    return inventory::find_device(state.devices, device_id) != nullptr;
}

adpp::Device BreadProviderRuntime::device_info(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id);
    return device == nullptr ? adpp::Device{} : device->descriptor;
}

adpp::CapabilitySet BreadProviderRuntime::capabilities(const std::string& device_id) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id);
    return device == nullptr ? adpp::CapabilitySet{} : device->capabilities;
}

sdk::AdapterReadResult BreadProviderRuntime::read(const std::string& device_id,
                                                  const std::vector<std::string>& signal_ids) {
    const runtime::RuntimeState state = runtime::snapshot();
    const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id);
    if (device == nullptr) {
        return {false, adpp::Status::CODE_NOT_FOUND, "unknown device_id", {}};
    }
    // Under a lease a read feeds nothing, so only a call ends the keepalive.
    if (!watchdog::uses_lease(*device)) {
        runtime::note_contact(device_id);
    }
    crumbs::Session* session = runtime::session();
    if (session == nullptr) {
        return {false,
                adpp::Status::CODE_UNAVAILABLE,
                "no CRUMBS session (provider not ready; see its readiness for why)",
                {}};
    }

    // Pass signal_ids THROUGH — the §7.2 default-set expansion lives inside the
    // adapter (should_include / is_default_signal), not here.
    AdapterReadResult br = adapter_for(device->type).read_signals(*session, *device, signal_ids);
    if (br.ok) {
        // A recovery sends confirmed SETs, which a lease's feed must not split.
        std::optional<runtime::KeepaliveHold> hold;
        if (watchdog::uses_lease(*device)) {
            hold.emplace(device_id);
        }
        const bool recovered = handle_recovery(session, *device, state.config);
        refresh_watchdog(*session, *device, state, recovered);
    }
    sdk::AdapterReadResult out;
    out.ok = br.ok;
    out.error_code = br.error_code;
    out.error_message = std::move(br.error_message);
    out.values = std::move(br.values);
    return out;
}

sdk::AdapterCallResult BreadProviderRuntime::call(const std::string& device_id, uint32_t function_id,
                                                  const sdk::ValueMap& args) {
    const runtime::RuntimeState state = runtime::snapshot();
    const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id);
    if (device == nullptr) {
        return sdk::call_not_found("unknown device_id");
    }
    const bool leased = watchdog::uses_lease(*device);
    std::optional<runtime::KeepaliveHold> hold;
    if (leased) {
        hold.emplace(device_id);
    } else {
        runtime::note_contact(device_id);
    }
    // The SDK already resolved §6.2 (function_id is final); verify it exists.
    if (!inventory::function_exists(*device, function_id, "")) {
        return sdk::call_not_found("unknown function_id");
    }

    // §8.3: delegate to bread's existing two-stage composer (qualified to avoid
    // colliding with this method). build_frame validates args BEFORE the null-
    // session guard, so a null session yields INVALID_ARGUMENT/OUT_OF_RANGE on
    // bad args and CODE_UNAVAILABLE only on valid-but-no-hardware.
    const bool clears_trip = is_clear_watchdog_trip(*device, function_id);
    const std::function<AdapterCallResult()> send = [&] {
        return anolis_provider_bread::call(adapter_for(device->type), runtime::session(), *device, function_id, args);
    };
    AdapterCallResult br = clears_trip && runtime::session() != nullptr
                               ? watchdog::clear_trip(*runtime::session(), *device, send)
                               : send();
    if (!br.ok) {
        return {br.ok, br.error_code, std::move(br.error_message)};
    }
    // Under a lease only an applied command the firmware counts feeds the
    // watchdog (watchdog::feeds_lease), so only such a call ends the
    // keepalive: not a trip clear, nor SET_PID, SET_PERIODS or SET_TC_SELECT.
    if (leased) {
        crumbs::RawFrame sent;
        if (adapter_for(device->type).build_frame(function_id, args, sent).ok &&
            watchdog::feeds_lease(device->type, sent.opcode)) {
            runtime::note_contact(device_id);
        }
    }
    const bool recovered = handle_recovery(runtime::session(), *device, state.config);
    if (clears_trip) {
        return confirm_trip_cleared(*device);
    }
    if (crumbs::Session* session = runtime::session()) {
        refresh_watchdog(*session, *device, state, recovered);
    }
    return {br.ok, br.error_code, std::move(br.error_message)};
}

std::optional<uint32_t> BreadProviderRuntime::resolve_function_id(const std::string& device_id,
                                                                  const std::string& function_name) const {
    const runtime::RuntimeState state = runtime::snapshot();
    const inventory::InventoryDevice* device = inventory::find_device(state.devices, device_id);
    if (device == nullptr) {
        return std::nullopt;
    }
    for (const auto& function : device->capabilities.functions()) {
        if (function.name() == function_name) {
            return function.function_id();
        }
    }
    return std::nullopt;
}

}  // namespace anolis_provider_bread
