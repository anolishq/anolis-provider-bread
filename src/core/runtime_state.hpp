#pragma once

/**
 * @file runtime_state.hpp
 * @brief Process-wide runtime snapshot and session access for the BREAD
 * provider.
 */

#include <chrono>
#include <map>
#include <string>
#include <vector>

#include "anolis/provider_sdk/host_check.hpp"
#include "config/provider_config.hpp"
#include "devices/common/inventory.hpp"
#include "devices/common/watchdog.hpp"

// Forward declaration — callers that need the full Session type must include
// crumbs/session.hpp themselves.
namespace anolis_provider_bread::crumbs {
class Session;
}  // namespace anolis_provider_bread::crumbs

namespace anolis_provider_bread::runtime {

/**
 * @brief Snapshot of provider startup state exposed to handlers and health
 * code.
 *
 * The live CRUMBS session is stored separately and accessed through
 * `session()`. This snapshot keeps the inventory and startup diagnostics that
 * handlers need without exposing session ownership details.
 */
/** @brief A watchdog status reply and when it arrived, on a monotonic clock. */
struct WatchdogReading {
    watchdog::WatchdogStatus status;
    std::chrono::steady_clock::time_point received;
};

struct RuntimeState {
    ProviderConfig config;
    std::vector<inventory::InventoryDevice> devices;
    bool ready = false;
    std::string startup_message;
    std::chrono::system_clock::time_point started_at;
    // Set when the provider first becomes ready; init_time_ms = ready_at - started_at.
    std::chrono::system_clock::time_point ready_at;
    // Discovery diagnostics
    std::string inventory_mode;
    int unsupported_probe_count = 0;
    std::vector<std::string> missing_expected_ids;
    // Probe-failure detail per missing-expected id (#104), when known.
    std::map<std::string, std::string> missing_expected_details;
    // Host requirements checked at startup (executable profile v1 §6); empty in
    // mock mode. When one is unmet, or the bus will not open, the provider stays
    // up and not ready with no devices instead of exiting.
    std::vector<anolis::provider_sdk::host_check::Requirement> host_requirements;
    // Per device id, the `safe_outputs` health metric (#195): "set", "not set:
    // <why>", or "left" under provider.outputs_on_startup: leave.
    std::map<std::string, std::string> safe_outputs;
    // Per device id, the last successful command-watchdog status read on the
    // I/O path, which health reports with its age (#199,
    // anolis-provider-sdk docs/metrics.md). A failed read leaves it in place.
    std::map<std::string, WatchdogReading> watchdog_readings;
};

/** @brief Record a device's `safe_outputs` metric after it was driven safe again. */
void record_safe_outputs(const std::string &device_id, std::string metric);

/**
 * @brief Record a device's watchdog status, as read from its reply at
 * `received` (now by default; tests pass an older time).
 */
void record_watchdog_reading(const std::string &device_id, const watchdog::WatchdogStatus &status,
                             std::chrono::steady_clock::time_point received = std::chrono::steady_clock::now());

/** @brief Reset runtime state and destroy any live session/transport pair. */
void reset();

/**
 * @brief Initialize runtime state from config, including live discovery when
 * available.
 *
 * `budget` is the time the caller can wait, the runtime's WaitReady
 * `max_wait_ms_hint` (anolishq/anolis-protocol#76); 0 means no limit.
 * Discovery stops probing kDiscoveryMargin before it runs out, leaving room for
 * a probe already under way, and expected devices left unprobed are reported
 * missing. A start-up that throws, such as a failed bus scan in scan mode,
 * leaves the provider up and not ready with the reason, the same as an
 * unmet host requirement.
 */
void initialize(const ProviderConfig &config, std::chrono::milliseconds budget = std::chrono::milliseconds{0});

/**
 * @brief How long before the end of the budget discovery stops starting probes.
 *
 * One probe of an address that does not answer waits out the bus: 1.25-2 s
 * per failed probe with the backplane unpowered (2026-10-19), one write each,
 * since ETIMEDOUT is not retried. The margin covers that probe with room to
 * spare.
 */
inline constexpr std::chrono::milliseconds kDiscoveryMargin{3000};

/** @brief Return a copy of the current runtime snapshot. */
RuntimeState snapshot();

/**
 * @brief Return the live CRUMBS session, or `nullptr` when no live session
 * exists.
 *
 * Lifetime:
 * The returned pointer remains valid until the next `reset()` or successful
 * `initialize()` call replaces the owned session.
 */
crumbs::Session *session();

/**
 * @brief The runtime has read or called `device_id`: stop feeding its armed
 * watchdog (#190). A no-op once feeding has stopped.
 */
void note_contact(const std::string &device_id);

/**
 * @brief Keeps the keepalive from feeding `device_id` while this lives, so
 * that a feed cannot come between a SET and its GET_ACK (#306). One already
 * due is sent first. Do not nest: the inner one's end releases the device.
 */
class KeepaliveHold {
public:
    explicit KeepaliveHold(std::string device_id);
    ~KeepaliveHold();
    KeepaliveHold(const KeepaliveHold &) = delete;
    KeepaliveHold &operator=(const KeepaliveHold &) = delete;

private:
    std::string device_id_;
};

}  // namespace anolis_provider_bread::runtime
