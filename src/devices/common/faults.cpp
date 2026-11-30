#include "devices/common/faults.hpp"

#include "devices/common/adapter_helpers.hpp"
#include "devices/common/bread_compatibility.hpp"

extern "C" {
#include <bread/bread_faults.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
}

namespace anolis_provider_bread::faults {

bool supported(const inventory::InventoryDevice &device) {
    switch (device.type) {
        case DeviceType::Rlht:
            return (device.capability_profile.flags & RLHT_CAP_FAULTS) != 0u;
        case DeviceType::Dcmt:
            return (device.capability_profile.flags & DCMT_CAP_FAULTS) != 0u;
    }
    return false;
}

crumbs::SessionStatus query(crumbs::Session &session, const inventory::InventoryDevice &device, uint8_t &out) {
    crumbs::RawFrame frame;
    // A side query: it follows the device's GET_STATE in the same read (#265).
    crumbs::SessionStatus status =
        session.query_read_side(static_cast<uint8_t>(device.address), BREAD_OP_GET_FAULTS, frame);
    if (!status) {
        return status;
    }
    const uint8_t type_id = inventory::bread_type_id(device.type);
    if (frame.type_id != type_id || frame.opcode != BREAD_OP_GET_FAULTS) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed, "unexpected faults reply header");
    }
    bread_faults_result_t parsed{};
    if (bread_faults_parse_payload(frame.payload.data(), static_cast<uint8_t>(frame.payload.size()), &parsed) != 0) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed, "failed to parse faults payload");
    }
    out = parsed.faults;
    return crumbs::SessionStatus::success();
}

void append_signal(crumbs::Session &session, const inventory::InventoryDevice &device, bool asked,
                   std::vector<anolis::deviceprovider::v1::SignalValue> &values) {
    if (!asked || !supported(device)) {
        return;
    }
    uint8_t bits = 0;
    const bool read = query(session, device, bits).ok();
    values.push_back(make_signal_value(kSignalId, make_uint64_val(read ? bits : 0u),
                                       read ? anolis::deviceprovider::v1::SignalValue::QUALITY_OK
                                            : anolis::deviceprovider::v1::SignalValue::QUALITY_UNKNOWN));
}

}  // namespace anolis_provider_bread::faults
