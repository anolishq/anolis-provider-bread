#include "devices/common/safe_outputs.hpp"

#include <string>

#include "devices/common/device_adapter.hpp"

extern "C" {
#include <bread/bread_refuse.h>
}

namespace anolis_provider_bread::safe_outputs {

Result drive(crumbs::Session &session, const inventory::InventoryDevice &device) {
    const DeviceAdapter &adapter = adapter_for(device.type);
    Result result;
    for (const SafeOutputStep &step : adapter.safe_output_steps()) {
        const AdapterCallResult sent = call(adapter, &session, device, step.function_id, step.args);
        const bool not_needed = !sent.ok && sent.refusal_reason == BREAD_REFUSE_WRONG_MODE &&
                                (device.capability_profile.flags & step.wrong_mode_is_done_with_caps) != 0;
        if (!sent.ok && !not_needed) {
            result.ok = false;
            if (!result.failures.empty()) {
                result.failures += "; ";
            }
            result.failures += step.name + ": " + sent.error_message;
        }
    }
    return result;
}

std::string to_metric(const Result &result) { return result.ok ? "set" : "not set: " + result.failures; }

}  // namespace anolis_provider_bread::safe_outputs
