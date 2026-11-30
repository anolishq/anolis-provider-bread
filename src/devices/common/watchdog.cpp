#include "devices/common/watchdog.hpp"

#include <string>

#include "logging/logger.hpp"

extern "C" {
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
}

namespace anolis_provider_bread::watchdog {
namespace {

uint32_t capability_flag_for(DeviceType type) {
    switch (type) {
        case DeviceType::Rlht:
            return RLHT_CAP_CMD_WATCHDOG;
        case DeviceType::Dcmt:
            return DCMT_CAP_CMD_WATCHDOG;
    }
    return 0;
}

uint32_t lease_flag_for(DeviceType type) {
    switch (type) {
        case DeviceType::Rlht:
            return RLHT_CAP_WATCHDOG_LEASE;
        case DeviceType::Dcmt:
            return DCMT_CAP_WATCHDOG_LEASE;
    }
    return 0;
}

}  // namespace

bool capability_supported(const inventory::InventoryDevice &device) {
    const uint32_t flag = capability_flag_for(device.type);
    return flag != 0 && (device.capability_profile.flags & flag) != 0;
}

bool uses_lease(const inventory::InventoryDevice &device) {
    const uint32_t flag = lease_flag_for(device.type);
    return device.command_watchdog_lease && flag != 0 && (device.capability_profile.flags & flag) != 0;
}

crumbs::SessionStatus send_set_watchdog(crumbs::Session &session, const inventory::InventoryDevice &device) {
    const auto timeout_ms = static_cast<uint16_t>(device.command_watchdog_ms);
    crumbs::RawFrame frame;
    frame.type_id = inventory::bread_type_id(device.type);
    frame.opcode = BREAD_OP_SET_WATCHDOG;
    frame.payload = {static_cast<uint8_t>(timeout_ms & 0xFFu), static_cast<uint8_t>((timeout_ms >> 8) & 0xFFu)};
    if (uses_lease(device)) {
        frame.payload.push_back(BREAD_WATCHDOG_FLAG_COMMANDS_ONLY);
    }
    return session.send(static_cast<uint8_t>(device.address), frame);
}

void arm_if_configured(crumbs::Session &session, const inventory::InventoryDevice &device, const char *context) {
    if (device.command_watchdog_ms <= 0) {
        return;
    }

    const std::string device_tag = device.descriptor.device_id() + " (" + format_i2c_address(device.address) + ")";

    if (!capability_supported(device)) {
        logging::warning("watchdog: " + device_tag + " has command_watchdog_ms configured but firmware does not " +
                         "advertise CMD_WATCHDOG capability, not arming (" + context + ")");
        return;
    }

    if (device.command_watchdog_lease && !uses_lease(device)) {
        logging::warning("watchdog: " + device_tag + " has command_watchdog_lease configured but firmware does not " +
                         "advertise WATCHDOG_LEASE; arming it fed by any traffic (" + context + ")");
    }
    const crumbs::SessionStatus status = send_set_watchdog(session, device);
    if (status) {
        logging::info("watchdog: armed " + device_tag + " at " + std::to_string(device.command_watchdog_ms) + " ms" +
                      (uses_lease(device) ? " as a commands-only lease" : "") + " (" + context + ")");
    } else {
        logging::warning("watchdog: failed to arm " + device_tag + " (" + context + "): " + status.message);
    }
}

bool feeds_lease(DeviceType type, uint8_t opcode) {
    if (opcode == BREAD_OP_SET_WATCHDOG) {
        return true;
    }
    switch (type) {
        case DeviceType::Dcmt:
            return opcode == DCMT_OP_SET_OPEN_LOOP || opcode == DCMT_OP_SET_BRAKE || opcode == DCMT_OP_SET_MODE ||
                   opcode == DCMT_OP_SET_SETPOINT;
        case DeviceType::Rlht:
            return opcode == RLHT_OP_SET_MODE || opcode == RLHT_OP_SET_SETPOINTS || opcode == RLHT_OP_SET_OPEN_DUTY;
    }
    return false;
}

void refresh_lease_before_clear(crumbs::Session &session, const inventory::InventoryDevice &device) {
    if (device.command_watchdog_ms <= 0 || !capability_supported(device) || !uses_lease(device)) {
        return;
    }
    if (const crumbs::SessionStatus status = send_set_watchdog(session, device); !status) {
        logging::warning("watchdog: " + device.descriptor.device_id() + " (" + format_i2c_address(device.address) +
                         "): refreshing the lease before the trip clear failed: " + status.message);
    }
}

bool rearm_if_rebooted(crumbs::Session &session, const inventory::InventoryDevice &device,
                       const WatchdogStatus &status) {
    if (device.command_watchdog_ms <= 0 || !capability_supported(device) || status.armed || status.tripped) {
        return false;
    }
    // A reboot is not the only way to disarm: the slice serial console's
    // WDOG=0 does it locally (#151). trip_count resets at boot, so a nonzero
    // count rules the reboot out.
    const std::string cause = status.trip_count == 0 ? "reboot or local WDOG=0, trip_count=0"
                                                     : "local WDOG=0: trip_count=" + std::to_string(status.trip_count) +
                                                           " rules out a reboot";
    logging::warning("watchdog: " + device.descriptor.device_id() + " (" + format_i2c_address(device.address) +
                     ") reports disarmed (" + cause + ")");
    arm_if_configured(session, device, "reported disarmed");
    return true;
}

crumbs::SessionStatus query_status(crumbs::Session &session, const inventory::InventoryDevice &device,
                                   WatchdogStatus &out, bool side) {
    crumbs::RawFrame frame;
    crumbs::SessionStatus status =
        side ? session.query_read_side(static_cast<uint8_t>(device.address), BREAD_OP_GET_WATCHDOG, frame)
             : session.query_read(static_cast<uint8_t>(device.address), BREAD_OP_GET_WATCHDOG, frame);
    if (!status) {
        return status;
    }
    if (frame.opcode != BREAD_OP_GET_WATCHDOG) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed,
                                              "unexpected watchdog reply opcode");
    }

    bread_watchdog_result_t parsed{};
    if (bread_watchdog_parse_payload(frame.payload.data(), static_cast<uint8_t>(frame.payload.size()), &parsed) != 0) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed,
                                              "failed to parse watchdog payload");
    }

    out.armed = parsed.armed != 0;
    out.timeout_ms = parsed.timeout_ms;
    out.tripped = parsed.tripped != 0;
    out.trip_count = parsed.trip_count;
    return crumbs::SessionStatus::success();
}

ClearReadback read_back_clear(crumbs::Session &session, const inventory::InventoryDevice &device, WatchdogStatus &out) {
    WatchdogStatus status;
    if (!query_status(session, device, status)) {
        return ClearReadback::ReadFailed;
    }
    out = status;
    return status.tripped ? ClearReadback::StillTripped : ClearReadback::Cleared;
}

}  // namespace anolis_provider_bread::watchdog
