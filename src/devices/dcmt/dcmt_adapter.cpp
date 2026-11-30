#include "devices/dcmt/dcmt_adapter.hpp"

/**
 * @file dcmt_adapter.cpp
 * @brief DCMT payload decoding and control-call encoding for the BREAD
 * provider.
 */

#include <string>

#include "devices/common/faults.hpp"
#include "devices/common/set_confirm.hpp"

extern "C" {
#include <bread/bread_faults.h>
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
}

namespace anolis_provider_bread::dcmt {
namespace {

// ---------------------------------------------------------------------------
// DCMT GET_STATE fixed payload layout is owned by bread-crumbs-contracts:
//   [mode][m1_pwm][m2_pwm][sp1][sp2][pos1][pos2][spd1][spd2][brakes][estop]
//   [estop_count]  (20 bytes, module major 2 and later)
//
// The provider keeps the stable ADPP signal surface:
//   open-loop:       target/value = PWM output
//   closed-position: target = setpoint, value = encoder position
//   closed-speed:    target = setpoint, value = tachometer speed
// ---------------------------------------------------------------------------

constexpr const char *kSigMode = "mode";
constexpr const char *kSigMotor1Tgt = "motor1_target";
constexpr const char *kSigMotor2Tgt = "motor2_target";
constexpr const char *kSigMotor1Val = "motor1_value";
constexpr const char *kSigMotor2Val = "motor2_value";
constexpr const char *kSigMotor1Brake = "motor1_brake";
constexpr const char *kSigMotor2Brake = "motor2_brake";
constexpr const char *kSigEstop = "estop";
constexpr const char *kSigEstopCount = "estop_count";
// GET_INPUTS (DCMT_CAP_INPUTS, contracts 0.12): raw averaged ADC counts of
// the encoder-header pins built as analog inputs, and the ADC resolution.
constexpr const char *kSigInputBits = "input_adc_bits";
struct InputPin {
    const char *signal;
    uint8_t valid_bit;
    uint16_t dcmt_inputs_t::*counts;
};
constexpr InputPin kInputPins[] = {
    {"input_p1a", DCMT_INPUT_VALID_P1A, &dcmt_inputs_t::p1a},
    {"input_p1b", DCMT_INPUT_VALID_P1B, &dcmt_inputs_t::p1b},
    {"input_p2a", DCMT_INPUT_VALID_P2A, &dcmt_inputs_t::p2a},
    {"input_p2b", DCMT_INPUT_VALID_P2B, &dcmt_inputs_t::p2b},
};

struct DcmtState {
    uint8_t mode = 0;
    int16_t target1 = 0;
    int16_t target2 = 0;
    int16_t value1 = 0;
    int16_t value2 = 0;
    uint8_t brakes = 0;
    uint8_t estop = 0;
    uint8_t estop_count = 0;
};

bool parse_state(const std::vector<uint8_t> &payload, DcmtState &out) {
    // Wire layout extraction is owned by bread-crumbs-contracts; this adapter
    // only maps the parsed state onto the mode-dependent ADPP signal surface.
    dcmt_state_result_t raw{};
    if (payload.size() > UINT8_MAX ||
        dcmt_parse_state_payload(payload.data(), static_cast<uint8_t>(payload.size()), &raw) != 0) {
        return false;
    }

    out.mode = raw.mode;
    out.brakes = raw.brakes;
    out.estop = raw.estop;
    out.estop_count = raw.estop_count;

    switch (raw.mode) {
        case DCMT_MODE_OPEN_LOOP:
            out.target1 = raw.m1_pwm;
            out.target2 = raw.m2_pwm;
            out.value1 = raw.m1_pwm;
            out.value2 = raw.m2_pwm;
            break;
        case DCMT_MODE_CLOSED_POSITION:
            if (!BREAD_IS_VALID_I16(raw.sp1) || !BREAD_IS_VALID_I16(raw.sp2)) return false;
            out.target1 = raw.sp1;
            out.target2 = raw.sp2;
            out.value1 = raw.pos1;
            out.value2 = raw.pos2;
            break;
        case DCMT_MODE_CLOSED_SPEED:
            if (!BREAD_IS_VALID_I16(raw.sp1) || !BREAD_IS_VALID_I16(raw.sp2) || !BREAD_IS_VALID_I16(raw.spd1) ||
                !BREAD_IS_VALID_I16(raw.spd2))
                return false;
            out.target1 = raw.sp1;
            out.target2 = raw.sp2;
            out.value1 = raw.spd1;
            out.value2 = raw.spd2;
            break;
        default:
            return false;
    }

    return true;
}

const char *mode_to_string(uint8_t mode) {
    switch (mode) {
        case DCMT_MODE_OPEN_LOOP:
            return "open_loop";
        case DCMT_MODE_CLOSED_POSITION:
            return "closed_position";
        case DCMT_MODE_CLOSED_SPEED:
            return "closed_speed";
        default:
            return "unknown";
    }
}

// [§7.2] Curated default signal set returned for an empty signal_ids request:
// measured motor values + brake states. Mode, targets, and estop are excluded
// (config/target/fault, not routine telemetry).
bool is_default_signal(const char *id) {
    const std::string s(id);
    return s == kSigMotor1Val || s == kSigMotor2Val || s == kSigMotor1Brake || s == kSigMotor2Brake;
}

bool should_include(const std::vector<std::string> &ids, const char *id) {
    if (ids.empty()) return is_default_signal(id);
    for (const auto &req : ids) {
        if (req == id) return true;
    }
    return false;
}

}  // namespace

AdapterReadResult read_signals(crumbs::Session &session, const inventory::InventoryDevice &device,
                               const std::vector<std::string> &signal_ids) {
    crumbs::RawFrame frame;
    // DCMT also uses one aggregate state frame; the adapter decodes the full
    // payload first and then filters signals to match the caller's request.
    const crumbs::SessionStatus status =
        session.query_read(static_cast<uint8_t>(device.address), DCMT_OP_GET_STATE, frame);

    if (!status.ok()) {
        return read_error_from_session(status, "DCMT GET_STATE");
    }

    if (frame.type_id != DCMT_TYPE_ID || frame.opcode != DCMT_OP_GET_STATE) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return {false, anolis::deviceprovider::v1::Status::CODE_INTERNAL, "unexpected DCMT GET_STATE frame header", {}};
    }

    DcmtState s;
    if (!parse_state(frame.payload, s)) {
        session.record_rejection(static_cast<uint8_t>(device.address));
        return {false,
                anolis::deviceprovider::v1::Status::CODE_INTERNAL,
                "DCMT GET_STATE payload too short or malformed",
                {}};
    }

    AdapterReadResult result;
    result.ok = true;
    auto &vals = result.values;

    if (should_include(signal_ids, kSigMode))
        vals.push_back(make_signal_value(kSigMode, make_string_val(mode_to_string(s.mode))));
    if (should_include(signal_ids, kSigMotor1Tgt))
        vals.push_back(make_signal_value(kSigMotor1Tgt, make_int64_val(s.target1)));
    if (should_include(signal_ids, kSigMotor2Tgt))
        vals.push_back(make_signal_value(kSigMotor2Tgt, make_int64_val(s.target2)));
    if (should_include(signal_ids, kSigMotor1Val))
        vals.push_back(make_signal_value(kSigMotor1Val, make_int64_val(s.value1)));
    if (should_include(signal_ids, kSigMotor2Val))
        vals.push_back(make_signal_value(kSigMotor2Val, make_int64_val(s.value2)));
    if (should_include(signal_ids, kSigMotor1Brake))
        vals.push_back(make_signal_value(kSigMotor1Brake, make_bool_val((s.brakes & 0x01u) != 0u)));
    if (should_include(signal_ids, kSigMotor2Brake))
        vals.push_back(make_signal_value(kSigMotor2Brake, make_bool_val((s.brakes & 0x02u) != 0u)));
    if (should_include(signal_ids, kSigEstop))
        vals.push_back(make_signal_value(kSigEstop, make_bool_val(s.estop != 0u)));
    if (should_include(signal_ids, kSigEstopCount))
        vals.push_back(make_signal_value(kSigEstopCount, make_uint64_val(s.estop_count)));

    // Analog inputs: one GET_INPUTS, sent only when one of its signals is
    // asked for and the firmware advertises it. Counts are reported raw;
    // converting them is the consumer's. A pin whose valid bit is clear has
    // no reading (the firmware sends 0), and a failed query reports every
    // asked-for input signal with QUALITY_UNKNOWN.
    if ((device.capability_profile.flags & DCMT_CAP_INPUTS) != 0u) {
        bool asked = should_include(signal_ids, kSigInputBits);
        for (const InputPin &pin : kInputPins) {
            asked = asked || should_include(signal_ids, pin.signal);
        }
        if (asked) {
            dcmt_inputs_t inputs{};
            crumbs::RawFrame inputs_frame;
            // A side query: it follows the device's GET_STATE in the same read,
            // so its failure arms no recovery (#265).
            bool read =
                session.query_read_side(static_cast<uint8_t>(device.address), DCMT_OP_GET_INPUTS, inputs_frame).ok();
            if (read && (inputs_frame.type_id != DCMT_TYPE_ID || inputs_frame.opcode != DCMT_OP_GET_INPUTS ||
                         inputs_frame.payload.size() > UINT8_MAX ||
                         dcmt_parse_inputs_payload(inputs_frame.payload.data(),
                                                   static_cast<uint8_t>(inputs_frame.payload.size()), &inputs) != 0)) {
                // A reply that is not a GET_INPUTS, counted as GET_STATE's are.
                session.record_rejection(static_cast<uint8_t>(device.address));
                read = false;
            }
            constexpr auto kUnknown = anolis::deviceprovider::v1::SignalValue::QUALITY_UNKNOWN;
            constexpr auto kOk = anolis::deviceprovider::v1::SignalValue::QUALITY_OK;
            for (const InputPin &pin : kInputPins) {
                if (should_include(signal_ids, pin.signal)) {
                    const bool valid = read && (inputs.valid & pin.valid_bit) != 0u;
                    vals.push_back(make_signal_value(pin.signal, make_uint64_val(valid ? inputs.*pin.counts : 0u),
                                                     valid ? kOk : kUnknown));
                }
            }
            if (should_include(signal_ids, kSigInputBits)) {
                vals.push_back(
                    make_signal_value(kSigInputBits, make_uint64_val(read ? inputs.bits : 0u), read ? kOk : kUnknown));
            }
        }
    }

    // Latched faults: a second query, only when asked for (faults.hpp).
    faults::append_signal(session, device, should_include(signal_ids, faults::kSignalId), vals);

    return result;
}

// §8.3: validation + frame encoding only — no session, so the handler can
// validate arguments before checking hardware availability.
AdapterCallResult build_frame(uint32_t function_id, const ValueMap &args, crumbs::RawFrame &frame) {
    frame.type_id = DCMT_TYPE_ID;

    switch (function_id) {
        // Function IDs must stay aligned with the capability definitions published
        // by the inventory layer for DCMT devices.
        case 1: {  // set_open_loop
            int64_t m1 = 0, m2 = 0;
            if (!get_arg_int64(args, "motor1_pwm", m1)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor1_pwm (int64)"};
            }
            if (!get_arg_int64(args, "motor2_pwm", m2)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor2_pwm (int64)"};
            }
            if (m1 < -255 || m1 > 255 || m2 < -255 || m2 > 255) {
                return {false, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE,
                        "motor PWM values must be in [-255, 255]"};
            }
            frame.opcode = DCMT_OP_SET_OPEN_LOOP;
            append_i16_le(frame.payload, static_cast<int16_t>(m1));
            append_i16_le(frame.payload, static_cast<int16_t>(m2));
            break;
        }
        case 2: {  // set_brake
            bool b1 = false, b2 = false;
            if (!get_arg_bool(args, "motor1_brake", b1)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor1_brake (bool)"};
            }
            if (!get_arg_bool(args, "motor2_brake", b2)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor2_brake (bool)"};
            }
            frame.opcode = DCMT_OP_SET_BRAKE;
            append_u8(frame.payload, b1 ? 1u : 0u);
            append_u8(frame.payload, b2 ? 1u : 0u);
            break;
        }
        case 3: {  // set_mode
            std::string mode;
            if (!get_arg_string(args, "mode", mode)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: mode (string)"};
            }
            uint8_t mode_byte = 0;
            if (mode == "open_loop") {
                mode_byte = DCMT_MODE_OPEN_LOOP;
            } else if (mode == "closed_position") {
                mode_byte = DCMT_MODE_CLOSED_POSITION;
            } else if (mode == "closed_speed") {
                mode_byte = DCMT_MODE_CLOSED_SPEED;
            } else {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "mode must be 'open_loop', 'closed_position', or 'closed_speed'"};
            }
            frame.opcode = DCMT_OP_SET_MODE;
            append_u8(frame.payload, mode_byte);
            break;
        }
        case 4: {  // set_setpoint
            int64_t t1 = 0, t2 = 0;
            if (!get_arg_int64(args, "motor1_target", t1)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor1_target (int64)"};
            }
            if (!get_arg_int64(args, "motor2_target", t2)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid arg: motor2_target (int64)"};
            }
            if (t1 < INT16_MIN || t1 > INT16_MAX || t2 < INT16_MIN || t2 > INT16_MAX) {
                return {false, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE,
                        "motor target values must be in [-32768, 32767]"};
            }
            frame.opcode = DCMT_OP_SET_SETPOINT;
            // `loop`, offered only with DCMT_CAP_SETPOINT_LOOP, selects the
            // 5-byte form, which writes only that loop's setpoints. Without
            // it, the 4-byte form: the position setpoints on firmware with
            // the capability, both loops' on firmware without (#217).
            if (args.contains("loop")) {
                std::string loop;
                if (!get_arg_string(args, "loop", loop) || (loop != "position" && loop != "speed")) {
                    return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                            "loop must be 'position' or 'speed'"};
                }
                append_u8(frame.payload, loop == "position" ? DCMT_PID_LOOP_POSITION : DCMT_PID_LOOP_SPEED);
            }
            append_i16_le(frame.payload, static_cast<int16_t>(t1));
            append_i16_le(frame.payload, static_cast<int16_t>(t2));
            break;
        }
        case 5:    // set_pid_x1000: position loop
        case 7: {  // set_speed_pid_x1000: speed loop (offered only with DCMT_CAP_CLOSED_LOOP_SPEED)
            uint64_t kp1 = 0, ki1 = 0, kd1 = 0, kp2 = 0, ki2 = 0, kd2 = 0;
            if (!get_arg_uint64(args, "kp1_x1000", kp1) || !get_arg_uint64(args, "ki1_x1000", ki1) ||
                !get_arg_uint64(args, "kd1_x1000", kd1) || !get_arg_uint64(args, "kp2_x1000", kp2) ||
                !get_arg_uint64(args, "ki2_x1000", ki2) || !get_arg_uint64(args, "kd2_x1000", kd2)) {
                return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                        "missing or invalid PID gain args (kp1/ki1/kd1/kp2/ki2/kd2_x1000, "
                        "all uint64)"};
            }
            if (kp1 > UINT16_MAX || ki1 > UINT16_MAX || kd1 > UINT16_MAX || kp2 > UINT16_MAX || ki2 > UINT16_MAX ||
                kd2 > UINT16_MAX) {
                return {false, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE,
                        "PID gain values must be in [0, 65535]"};
            }
            // From module major 2: u16 gains x1000 and a loop selector. Major 3
            // reads the speed loop's in PWM per RPM (kp) and PWM per RPM-second (ki).
            dcmt_set_pid_t pid{};
            pid.loop = function_id == 5 ? DCMT_PID_LOOP_POSITION : DCMT_PID_LOOP_SPEED;
            pid.kp1_x1000 = static_cast<uint16_t>(kp1);
            pid.ki1_x1000 = static_cast<uint16_t>(ki1);
            pid.kd1_x1000 = static_cast<uint16_t>(kd1);
            pid.kp2_x1000 = static_cast<uint16_t>(kp2);
            pid.ki2_x1000 = static_cast<uint16_t>(ki2);
            pid.kd2_x1000 = static_cast<uint16_t>(kd2);
            // Packed by the contracts codec, the same field list the firmware
            // parses. 13 bytes always fit a fresh message, so it cannot fail.
            crumbs_message_t msg;
            crumbs_msg_init(&msg, DCMT_TYPE_ID, DCMT_OP_SET_PID);
            (void)dcmt_set_pid_pack(&msg, &pid);
            frame.opcode = DCMT_OP_SET_PID;
            frame.payload.assign(msg.data, msg.data + msg.data_len);
            break;
        }
        case 6:  // clear_watchdog_trip: empty payload, operator-invoked only
            frame.opcode = BREAD_OP_CLEAR_WATCHDOG_TRIP;
            break;
        case 8:  // clear_faults: empty payload, operator-invoked only
            frame.opcode = BREAD_OP_CLEAR_FAULTS;
            break;
        default:
            return {false, anolis::deviceprovider::v1::Status::CODE_NOT_FOUND,
                    "unknown DCMT function_id " + std::to_string(function_id)};
    }

    // The frame is built; transmit() confirms it from the device's GET_ACK.
    return {true, anolis::deviceprovider::v1::Status::CODE_OK, "ok"};
}

AdapterCallResult transmit(crumbs::Session &session, const inventory::InventoryDevice &device,
                           const crumbs::RawFrame &frame) {
    // A nonzero motor command to a motor whose brake is engaged would be
    // confirmed and move nothing (#202): read the brakes first and refuse it.
    // A zero command always goes out, since safe states and mode hooks stop
    // motors that way. If the state can't be read, the command goes out as it
    // did before: this check says why nothing moves, it isn't an interlock.
    if (frame.opcode == DCMT_OP_SET_OPEN_LOOP || frame.opcode == DCMT_OP_SET_SETPOINT) {
        int16_t command1 = 0, command2 = 0;
        crumbs::RawFrame state_frame;
        DcmtState state;
        // The 5-byte SET_SETPOINT puts its loop byte before the targets.
        const size_t targets =
            frame.opcode == DCMT_OP_SET_SETPOINT && frame.payload.size() == DCMT_SET_SETPOINT_LOOP_PAYLOAD_LEN ? 1u
                                                                                                               : 0u;
        if (read_i16_le(frame.payload, targets, command1) && read_i16_le(frame.payload, targets + 2u, command2) &&
            (command1 != 0 || command2 != 0) &&
            // A side query: the command goes out whether or not it answers,
            // and its failure must not arm a recovery that undoes the command (#265).
            session.query_read_side(static_cast<uint8_t>(device.address), DCMT_OP_GET_STATE, state_frame).ok() &&
            state_frame.type_id == DCMT_TYPE_ID && state_frame.opcode == DCMT_OP_GET_STATE &&
            parse_state(state_frame.payload, state)) {
            for (const int motor : {1, 2}) {
                const int16_t command = motor == 1 ? command1 : command2;
                const bool braked = (state.brakes & (motor == 1 ? 0x01u : 0x02u)) != 0u;
                if (command != 0 && braked) {
                    const std::string m = "motor" + std::to_string(motor);
                    std::string message = m;
                    message += " brake is engaged, so the command would not move it; release it first with set_brake (";
                    message += m;
                    message += "_brake: false)";
                    return {false, anolis::deviceprovider::v1::Status::CODE_FAILED_PRECONDITION, message};
                }
            }
        }
    }
    // A device without encoders offers no closed-loop modes (#179); refuse
    // them here too, so a direct set_mode call cannot enter one.
    if (!device.encoders && frame.opcode == DCMT_OP_SET_MODE && !frame.payload.empty() &&
        frame.payload.front() != static_cast<uint8_t>(DCMT_MODE_OPEN_LOOP)) {
        return {false, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT,
                "closed-loop modes need encoders; this device is configured with encoders: false"};
    }
    return transmit_confirmed(session, device, frame, "DCMT SET command");
}

AdapterCallResult call(crumbs::Session &session, const inventory::InventoryDevice &device, uint32_t function_id,
                       const ValueMap &args) {
    crumbs::RawFrame frame;
    AdapterCallResult built = build_frame(function_id, args, frame);
    if (!built.ok) {
        return built;
    }
    return transmit(session, device, frame);
}

// Open loop first, so the zero PWM is the command the motors follow; then
// both motors at zero. The brakes are left as they are (#195).
std::vector<SafeOutputStep> safe_output_steps() {
    std::vector<SafeOutputStep> steps(2);
    steps[0].function_id = 3;
    steps[0].name = "set_mode";
    steps[0].args["mode"] = make_string_val("open_loop");
    steps[1].function_id = 1;
    steps[1].name = "set_open_loop";
    steps[1].args["motor1_pwm"] = make_int64_val(0);
    steps[1].args["motor2_pwm"] = make_int64_val(0);
    return steps;
}

}  // namespace anolis_provider_bread::dcmt
