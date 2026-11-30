#pragma once

/**
 * @file watchdog.hpp
 * @brief Firmware command-watchdog helpers (BREAD_OP_SET/GET_WATCHDOG).
 *
 * The watchdog is armed per device from `devices[].command_watchdog_ms` and
 * only when the probed capability flags advertise support
 * (DCMT_CAP_CMD_WATCHDOG / RLHT_CAP_CMD_WATCHDOG), so old firmware never sees
 * the opcode. Firmware boots disarmed, and a device reboot (e.g. an e-stop
 * that cuts backplane power) resets it — callers re-arm on the session's
 * address-recovery signal (#112), and when a status read on the I/O path finds
 * the device disarmed and not tripped (#148). A local WDOG=0 on the slice
 * serial console is undone the same way; `command_watchdog_ms: 0` keeps a
 * device disarmed.
 *
 * Arming never clears a trip on its own behalf. On firmware advertising
 * *_CAP_CLEAR_WATCHDOG_TRIP the trip latches and SET_WATCHDOG re-arms without
 * releasing it; the only provider path that sends BREAD_OP_CLEAR_WATCHDOG_TRIP
 * is the operator-invoked `clear_watchdog_trip` device function.
 */

#include <cstdint>
#include <functional>

#include "crumbs/session.hpp"
#include "devices/common/inventory.hpp"

namespace anolis_provider_bread::watchdog {

/**
 * @brief Firmware-reported watchdog status (BREAD_OP_GET_WATCHDOG payload).
 */
struct WatchdogStatus {
    bool armed = false;
    uint16_t timeout_ms = 0;
    bool tripped = false;
    uint8_t trip_count = 0;
};

/** @brief Report whether the device's capability flags advertise the watchdog. */
bool capability_supported(const inventory::InventoryDevice &device);

/**
 * @brief Whether the device's watchdog is armed as a commands-only lease:
 * `command_watchdog_lease` is set and the firmware advertises WATCHDOG_LEASE.
 * Then only actuating commands and SET_WATCHDOG refresh it, not polls.
 */
bool uses_lease(const inventory::InventoryDevice &device);

/**
 * @brief Send the device's SET_WATCHDOG: the 3-byte commands-only form when
 * uses_lease(), the 2-byte form otherwise. Sends nothing and logs nothing.
 */
crumbs::SessionStatus send_set_watchdog(crumbs::Session &session, const inventory::InventoryDevice &device);

/**
 * @brief Whether a command with this opcode refreshes a commands-only lease.
 *
 * The firmware's own list: the commands that can start motion or heat. DCMT:
 * SET_OPEN_LOOP, SET_BRAKE, SET_MODE and SET_SETPOINT (Slice_DCMT main.cpp);
 * RLHT: SET_MODE, SET_SETPOINTS and SET_OPEN_DUTY (Slice_RLHT main.cpp).
 * SET_WATCHDOG refreshes it too. SET_PID, SET_PERIODS, SET_TC_SELECT and
 * CLEAR_WATCHDOG_TRIP do not.
 */
bool feeds_lease(DeviceType type, uint8_t opcode);

/**
 * @brief Before CLEAR_WATCHDOG_TRIP on a leased device, re-send the lease.
 *
 * Under a commands-only lease CLEAR_WATCHDOG_TRIP stamps no liveness, so on a
 * board nothing has commanded for command_watchdog_ms the trip comes straight
 * back. SET_WATCHDOG stamps it and, on firmware with the latching trip, leaves
 * the trip in place for the clear to release. No-op for an unleased device.
 */
void refresh_lease_before_clear(crumbs::Session &session, const inventory::InventoryDevice &device);

/**
 * @brief Send a trip clear, re-sending a leased device's lease first.
 *
 * Calls refresh_lease_before_clear(), then @p send_clear, and returns its
 * result. The order is the point: a refresh after the clear lets an idle
 * leased board trip again before it.
 */
template <typename Result>
Result clear_trip(crumbs::Session &session, const inventory::InventoryDevice &device,
                  const std::function<Result()> &send_clear) {
    refresh_lease_before_clear(session, device);
    return send_clear();
}

/**
 * @brief Arm the device's watchdog when configured and supported; log outcome.
 *
 * No-op when `command_watchdog_ms` is 0. When configured but the capability
 * flag is absent, logs a warning once per call and sends nothing. A failed
 * send is logged but not fatal: the next recovery re-arm attempt retries.
 */
void arm_if_configured(crumbs::Session &session, const inventory::InventoryDevice &device, const char *context);

/**
 * @brief Re-arm a device whose status read shows it disarmed.
 *
 * Firmware boots disarmed, so a device configured to arm that reports
 * `armed == false` has rebooted or was disarmed locally with WDOG=0 (#151);
 * a reboot between two polls fails no operation, so the session's recovery
 * signal never fires (#148). Logs which case it is (a nonzero `trip_count`
 * rules out a reboot, which resets it) and re-arms through
 * arm_if_configured(). A tripped device is left alone: on firmware without the
 * CLEAR_WATCHDOG_TRIP capability SET_WATCHDOG clears a trip, and only an
 * operator may release that hold. No-op when the watchdog is not configured or
 * not supported.
 *
 * @return true when a re-arm was attempted.
 */
bool rearm_if_rebooted(crumbs::Session &session, const inventory::InventoryDevice &device,
                       const WatchdogStatus &status);

/**
 * @brief Query the device's watchdog status over the bus.
 *
 * @p side sends it as a side query (Session::query_read_side), for a read
 * that follows a successful read or call of the same device: its failure
 * then arms no recovery (#265).
 */
crumbs::SessionStatus query_status(crumbs::Session &session, const inventory::InventoryDevice &device,
                                   WatchdogStatus &out, bool side = false);

/** @brief What reading the status back after a trip clear found. */
enum class ClearReadback {
    Cleared,       ///< The device reports the watchdog not tripped.
    StillTripped,  ///< The device answered and still reports the trip.
    ReadFailed,    ///< The status could not be read.
};

/**
 * @brief Read the status back after `clear_watchdog_trip` (anolis-provider-sdk
 * docs/metrics.md, "Clearing a trip"): health reports a cached reading, so a
 * clear is confirmed by what the device says, not by the clear succeeding.
 *
 * @param out the reading, set unless the read failed
 */
ClearReadback read_back_clear(crumbs::Session &session, const inventory::InventoryDevice &device, WatchdogStatus &out);

}  // namespace anolis_provider_bread::watchdog
