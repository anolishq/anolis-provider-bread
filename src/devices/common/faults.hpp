#pragma once

/**
 * @file faults.hpp
 * @brief Latched slice faults (BREAD_OP_GET_FAULTS / CLEAR_FAULTS, contracts 0.11).
 *
 * A slice latches a fault it detects on a channel (a stalled DCMT motor, an
 * RLHT heater over temperature) until CLEAR_FAULTS, a local operator command
 * or a reboot. While any fault is latched it holds its safe state and refuses
 * commands that could start motion or heat with BREAD_REFUSE_FAULT. Support is
 * per type (DCMT_CAP_FAULTS, RLHT_CAP_FAULTS); without it neither opcode is
 * sent. The bits are the family's (DCMT_FAULT_*, RLHT_FAULT_*), reported as is.
 */

#include <cstdint>
#include <string>
#include <vector>

#include "anolis/deviceprovider/v1/telemetry.pb.h"
#include "crumbs/session.hpp"
#include "devices/common/inventory.hpp"

namespace anolis_provider_bread::faults {

/** @brief The device's `faults` signal id. */
inline constexpr const char *kSignalId = "faults";

/** @brief Whether the device's capability flags advertise latched faults. */
bool supported(const inventory::InventoryDevice &device);

/** @brief Query GET_FAULTS and parse the bits into @p out. */
crumbs::SessionStatus query(crumbs::Session &session, const inventory::InventoryDevice &device, uint8_t &out);

/**
 * @brief Append the `faults` signal to a read, for both families.
 *
 * Only when the firmware advertises faults and @p asked says the signal was
 * asked for: then one GET_FAULTS, its bits with QUALITY_OK, or 0 with
 * QUALITY_UNKNOWN when the query fails.
 */
void append_signal(crumbs::Session &session, const inventory::InventoryDevice &device, bool asked,
                   std::vector<anolis::deviceprovider::v1::SignalValue> &values);

}  // namespace anolis_provider_bread::faults
