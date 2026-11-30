#include "devices/common/faults.hpp"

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
    crumbs::SessionStatus status = session.query_read(static_cast<uint8_t>(device.address), BREAD_OP_GET_FAULTS, frame);
    if (!status) {
        return status;
    }
    if (frame.opcode != BREAD_OP_GET_FAULTS) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed, "unexpected faults reply opcode");
    }
    bread_faults_result_t parsed{};
    if (bread_faults_parse_payload(frame.payload.data(), static_cast<uint8_t>(frame.payload.size()), &parsed) != 0) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::DecodeFailed, "failed to parse faults payload");
    }
    out = parsed.faults;
    return crumbs::SessionStatus::success();
}

}  // namespace anolis_provider_bread::faults
