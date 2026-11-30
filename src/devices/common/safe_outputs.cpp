#include "devices/common/safe_outputs.hpp"

#include <format>
#include <string>

#include "devices/common/device_adapter.hpp"
#include "logging/logger.hpp"

extern "C" {
#include <bread/bread_refuse.h>
}

namespace anolis_provider_bread::safe_outputs {
namespace {

// After a WRONG_MODE refusal the step names as possibly not needed: read the
// signals it names, and say whether each is already 0 or less. `why` says
// what was found when it is not.
bool already_zero(const DeviceAdapter &adapter, crumbs::Session &session, const inventory::InventoryDevice &device,
                  const SafeOutputStep &step, std::string &why) {
    const AdapterReadResult read = adapter.read_signals(session, device, step.wrong_mode_is_done_if_zero);
    if (!read.ok) {
        why = "reading the stored values back failed: " + read.error_message;
        return false;
    }
    // Every signal named, each read with QUALITY_OK: a missing one, or a
    // placeholder value, is not a reading.
    bool zero = read.values.size() == step.wrong_mode_is_done_if_zero.size();
    std::string kept;
    for (const auto &value : read.values) {
        if (value.quality() != anolis::deviceprovider::v1::SignalValue::QUALITY_OK) {
            zero = false;
        }
        const double stored = value.value().double_value();
        if (stored > 0.0) {
            zero = false;
            kept += std::format("{}{} {:.1f}", kept.empty() ? "" : ", ", value.signal_id(), stored);
        }
    }
    if (!zero) {
        why = kept.empty() ? "the stored values could not be read" : "the device keeps " + kept;
    }
    return zero;
}

}  // namespace

Result drive(crumbs::Session &session, const inventory::InventoryDevice &device) {
    const DeviceAdapter &adapter = adapter_for(device.type);
    Result result;
    // A step that fails and a later one that succeeds arm a recovery, which
    // would run this pass again at the next contact, after whatever the
    // runtime then commands (#265). This pass is what a recovery runs, so a
    // recovery it arms itself is consumed when it ends. One pending before it,
    // or a failure on its last step, still stands.
    const auto address = static_cast<uint8_t>(device.address);
    const bool pending_before = session.recovery_pending(address);
    for (const SafeOutputStep &step : adapter.safe_output_steps()) {
        const AdapterCallResult sent = call(adapter, &session, device, step.function_id, step.args);
        if (sent.ok) {
            continue;
        }
        std::string failure = sent.error_message;
        if (sent.refusal_reason == BREAD_REFUSE_WRONG_MODE &&
            (device.capability_profile.flags & step.wrong_mode_is_done_with_caps) != 0) {
            std::string why;
            if (already_zero(adapter, session, device, step, why)) {
                logging::info("safe outputs: " + device.descriptor.device_id() + " refused " + step.name +
                              " as WRONG_MODE, and already holds what it would set; counted as done");
                continue;
            }
            failure += "; " + why;
        }
        result.ok = false;
        if (!result.failures.empty()) {
            result.failures += "; ";
        }
        result.failures += step.name + ": " + failure;
    }
    if (!pending_before) {
        (void)session.take_recovery(address);
    }
    return result;
}

std::string to_metric(const Result &result) { return result.ok ? "set" : "not set: " + result.failures; }

}  // namespace anolis_provider_bread::safe_outputs
