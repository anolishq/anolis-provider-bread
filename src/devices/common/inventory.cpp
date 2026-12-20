/**
 * @file inventory.cpp
 * @brief Capability and inventory assembly logic for discovered or seeded BREAD
 * devices.
 *
 * This layer converts raw probe results into stable ADPP device descriptors and
 * capability sets, including fallback behavior when capability discovery is not
 * available.
 */

#include "devices/common/inventory.hpp"

#include <algorithm>
#include <climits>
#include <format>
#include <iomanip>
#include <optional>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

extern "C" {
#include <bread/bread_caps.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
#include <crumbs_version.h>
}

#include "anolis/provider_sdk/claims.hpp"
#include "anolis/provider_sdk/i2c/claims.hpp"

namespace anolis_provider_bread::inventory {
namespace {

using ArgSpec = anolis::deviceprovider::v1::ArgSpec;
using FunctionSpec = anolis::deviceprovider::v1::FunctionSpec;
using SignalSpec = anolis::deviceprovider::v1::SignalSpec;

constexpr auto VT_BOOL = anolis::deviceprovider::v1::VALUE_TYPE_BOOL;
constexpr auto VT_INT64 = anolis::deviceprovider::v1::VALUE_TYPE_INT64;
constexpr auto VT_UINT64 = anolis::deviceprovider::v1::VALUE_TYPE_UINT64;
constexpr auto VT_DOUBLE = anolis::deviceprovider::v1::VALUE_TYPE_DOUBLE;
constexpr auto VT_STRING = anolis::deviceprovider::v1::VALUE_TYPE_STRING;

constexpr auto CAT_CONFIG = anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_CONFIG;
constexpr auto CAT_ACTUATE = anolis::deviceprovider::v1::FunctionPolicy_Category_CATEGORY_ACTUATE;

std::string format_u32_hex(uint32_t value) {
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
    return out.str();
}

std::string format_module_version(const ModuleVersion &version) {
    std::ostringstream out;
    out << static_cast<int>(version.module_major) << '.' << static_cast<int>(version.module_minor) << '.'
        << static_cast<int>(version.module_patch);
    return out.str();
}

std::string format_crumbs_version(uint16_t value) {
    std::ostringstream out;
    out << (value / 10000u) << '.' << ((value / 100u) % 100u) << '.' << (value % 100u);
    return out.str();
}

ArgSpec *add_arg(FunctionSpec &function, const std::string &name, anolis::deviceprovider::v1::ValueType type,
                 const std::string &description, bool required, const std::string &unit = "") {
    ArgSpec *arg = function.add_args();
    arg->set_name(name);
    arg->set_type(type);
    arg->set_description(description);
    arg->set_required(required);
    if (!unit.empty()) {
        arg->set_unit(unit);
    }
    return arg;
}

FunctionSpec *add_function(CapabilitySet &caps, uint32_t function_id, const std::string &name,
                           const std::string &description,
                           anolis::deviceprovider::v1::FunctionPolicy_Category category) {
    FunctionSpec *function = caps.add_functions();
    function->set_function_id(function_id);
    function->set_name(name);
    function->set_description(description);
    function->mutable_policy()->set_category(category);
    function->mutable_policy()->set_is_idempotent(false);
    // ADPP §8: declare a result so a successful call carries a verifiable payload
    // (populated in handle_call). Uniform `accepted` across all functions.
    ArgSpec *accepted = function->add_results();
    accepted->set_name("accepted");
    accepted->set_type(anolis::deviceprovider::v1::VALUE_TYPE_BOOL);
    accepted->set_description("Whether the call was accepted and applied.");
    accepted->set_required(true);
    return function;
}

void add_signal(CapabilitySet &caps, const std::string &signal_id, const std::string &description,
                anolis::deviceprovider::v1::ValueType type, const std::string &unit = "") {
    SignalSpec *signal = caps.add_signals();
    signal->set_signal_id(signal_id);
    signal->set_name(signal_id);
    signal->set_description(description);
    signal->set_value_type(type);
    signal->set_poll_hint_hz(1.0);
    signal->set_stale_after_ms(5000);
    if (!unit.empty()) {
        signal->set_unit(unit);
    }
}

constexpr const char *kClearTripDescription =
    "Clear a latched command-watchdog trip (firmware advertising CLEAR_WATCHDOG_TRIP). Operator action "
    "only: release the software e-stop and put the runtime in MANUAL first (CONFIG calls are refused "
    "while the e-stop is engaged, manual calls are blocked in AUTO, everything in IDLE). Never call it "
    "from a behaviour tree or a mode-transition hook; the runtime does not enforce allowed_modes. A "
    "clear resumes nothing: actuating commands sent while tripped were ignored, so command the device "
    "again afterwards.";
constexpr const char *kClearFaultsDescription =
    "Clear every latched fault (firmware advertising FAULTS): a stalled DCMT motor, an RLHT heater over "
    "temperature, not rising or with an open thermocouple. Operator action only, once the cause is fixed: "
    "release the software e-stop and put the runtime in MANUAL first (CONFIG calls are refused while the "
    "e-stop is engaged, manual calls are blocked in AUTO, everything in IDLE). Never call it from a "
    "behaviour tree or a mode-transition hook. A clear resumes nothing: while a fault was latched the "
    "slice held its safe state and refused commands that could move or heat, so command the device again "
    "afterwards.";
constexpr const char *kFaultsSignalDescription =
    "Latched fault bits, as GET_FAULTS reports them (DCMT_FAULT_* or RLHT_FAULT_*); 0 when none. While "
    "nonzero the slice holds its safe state and refuses commands that could move or heat.";
constexpr const char *kDcmtClearTripDescription =
    "Clear a latched command-watchdog trip (firmware advertising CLEAR_WATCHDOG_TRIP). Operator action "
    "only: release the software e-stop and put the runtime in MANUAL first (CONFIG calls are refused "
    "while the e-stop is engaged, manual calls are blocked in AUTO, everything in IDLE). Never call it "
    "from a behaviour tree or a mode-transition hook; the runtime does not enforce allowed_modes. A "
    "clear resumes nothing: the trip engaged both brakes and actuating commands sent while tripped "
    "were ignored, so command the device again afterwards, starting with set_brake(false, false).";

constexpr const char *kTcSelectDescription =
    "Choose the thermocouple each heater channel's closed loop follows. Heaters on two channels should not "
    "share one thermocouple. If the slice refuses one channel's change it still applies the other's, so a "
    "refused call may have changed one selection: read channel1_thermocouple and channel2_thermocouple back.";
constexpr const char *kTcSelectChannel1Description =
    "The thermocouple (1 or 2) channel 1's closed loop follows. A change is refused while that channel's "
    "heater is running in closed loop with a setpoint.";
constexpr const char *kTcSelectChannel2Description =
    "The thermocouple (1 or 2) channel 2's closed loop follows. A change is refused while that channel's "
    "heater is running in closed loop with a setpoint.";

CapabilitySet build_rlht_capabilities(uint32_t flags) {
    CapabilitySet caps;

    if ((flags & RLHT_CAP_MODE_CONTROL) != 0u) {
        auto *set_mode = add_function(caps, 1, "set_mode", "Set RLHT control mode.", CAT_CONFIG);
        auto *mode = add_arg(*set_mode, "mode", VT_STRING, "One of closed_loop or open_loop.", true);
        mode->add_allowed_values("closed_loop");
        mode->add_allowed_values("open_loop");
    }

    if ((flags & RLHT_CAP_SETPOINT_CONTROL) != 0u) {
        auto *set_setpoints =
            add_function(caps, 2, "set_setpoints", "Set RLHT channel temperature setpoints.", CAT_CONFIG);
        auto *sp1_arg = add_arg(*set_setpoints, "setpoint1_c", VT_DOUBLE, "Channel 1 target temperature.", true, "C");
        sp1_arg->set_min_double(-3276.7);
        sp1_arg->set_max_double(3276.7);
        auto *sp2_arg = add_arg(*set_setpoints, "setpoint2_c", VT_DOUBLE, "Channel 2 target temperature.", true, "C");
        sp2_arg->set_min_double(-3276.7);
        sp2_arg->set_max_double(3276.7);
    }

    if ((flags & RLHT_CAP_PID_TUNING) != 0u) {
        auto *set_pid = add_function(caps, 3, "set_pid_x10",
                                     "Set RLHT PID gains encoded x10, in ms of relay on-time: kp in ms/C, ki in "
                                     "ms/(C s), kd in ms s/C.",
                                     CAT_CONFIG);
        auto *kp1_arg = add_arg(*set_pid, "kp1_x10", VT_UINT64, "Channel 1 proportional gain x10.", true);
        kp1_arg->set_min_uint64(0);
        kp1_arg->set_max_uint64(255);
        auto *ki1_arg = add_arg(*set_pid, "ki1_x10", VT_UINT64, "Channel 1 integral gain x10.", true);
        ki1_arg->set_min_uint64(0);
        ki1_arg->set_max_uint64(255);
        auto *kd1_arg = add_arg(*set_pid, "kd1_x10", VT_UINT64, "Channel 1 derivative gain x10.", true);
        kd1_arg->set_min_uint64(0);
        kd1_arg->set_max_uint64(255);
        auto *kp2_arg = add_arg(*set_pid, "kp2_x10", VT_UINT64, "Channel 2 proportional gain x10.", true);
        kp2_arg->set_min_uint64(0);
        kp2_arg->set_max_uint64(255);
        auto *ki2_arg = add_arg(*set_pid, "ki2_x10", VT_UINT64, "Channel 2 integral gain x10.", true);
        ki2_arg->set_min_uint64(0);
        ki2_arg->set_max_uint64(255);
        auto *kd2_arg = add_arg(*set_pid, "kd2_x10", VT_UINT64, "Channel 2 derivative gain x10.", true);
        kd2_arg->set_min_uint64(0);
        kd2_arg->set_max_uint64(255);
        // The 12-byte SET_PID, u16 gains x1000 (contracts 0.11, #217), beside
        // the x10 form. Only where advertised: older firmware would read its
        // first 6 bytes as x10 gains.
        if ((flags & RLHT_CAP_PID_X1000) != 0u) {
            auto *wide =
                add_function(caps, 9, "set_pid_x1000",
                             "Set RLHT PID gains encoded x1000: gain = value / 1000, 0 to 65.535, in ms of relay "
                             "on-time: kp in ms/C, ki in ms/(C s), kd in ms s/C.",
                             CAT_CONFIG);
            for (const auto &[name, description] : std::initializer_list<std::pair<const char *, const char *>>{
                     {"kp1_x1000", "Channel 1 proportional gain x1000."},
                     {"ki1_x1000", "Channel 1 integral gain x1000."},
                     {"kd1_x1000", "Channel 1 derivative gain x1000."},
                     {"kp2_x1000", "Channel 2 proportional gain x1000."},
                     {"ki2_x1000", "Channel 2 integral gain x1000."},
                     {"kd2_x1000", "Channel 2 derivative gain x1000."}}) {
                auto *gain = add_arg(*wide, name, VT_UINT64, description, true);
                gain->set_min_uint64(0);
                gain->set_max_uint64(UINT16_MAX);
            }
        }
    }

    if ((flags & RLHT_CAP_PERIOD_CONTROL) != 0u) {
        auto *set_periods = add_function(caps, 4, "set_periods_ms", "Set RLHT relay periods.", CAT_CONFIG);
        // The range Slice_RLHT acts on; it clamps or refuses anything outside it (#162).
        auto *p1_arg = add_arg(*set_periods, "period1_ms", VT_UINT64, "Relay 1 period.", true, "ms");
        p1_arg->set_min_uint64(RLHT_PERIOD_MIN_MS);
        p1_arg->set_max_uint64(RLHT_PERIOD_MAX_MS);
        auto *p2_arg = add_arg(*set_periods, "period2_ms", VT_UINT64, "Relay 2 period.", true, "ms");
        p2_arg->set_min_uint64(RLHT_PERIOD_MIN_MS);
        p2_arg->set_max_uint64(RLHT_PERIOD_MAX_MS);
    }

    if ((flags & RLHT_CAP_TC_SELECT) != 0u) {
        // Each argument names a heater channel and selects the thermocouple its
        // closed loop follows. Slice_RLHT accepts only 1 or 2, and refuses to
        // change a channel's selection while that heater runs from it (#221).
        auto *set_tc_select = add_function(caps, 5, "set_tc_select", kTcSelectDescription, CAT_CONFIG);
        for (const auto &[arg_name, arg_description] : {
                 std::pair{"channel1_thermocouple", kTcSelectChannel1Description},
                 std::pair{"channel2_thermocouple", kTcSelectChannel2Description},
             }) {
            auto *arg = add_arg(*set_tc_select, arg_name, VT_UINT64, arg_description, true);
            arg->set_min_uint64(kRlhtThermocoupleMin);
            arg->set_max_uint64(kRlhtThermocoupleMax);
        }
    }

    if ((flags & RLHT_CAP_OPEN_DUTY_CONTROL) != 0u) {
        auto *set_open_duty =
            add_function(caps, 6, "set_open_duty_pct", "Set RLHT open-loop duty percentages.", CAT_ACTUATE);
        auto *d1_arg = add_arg(*set_open_duty, "duty1_pct", VT_UINT64, "Channel 1 duty cycle percentage.", true, "%");
        d1_arg->set_min_uint64(0);
        d1_arg->set_max_uint64(100);
        auto *d2_arg = add_arg(*set_open_duty, "duty2_pct", VT_UINT64, "Channel 2 duty cycle percentage.", true, "%");
        d2_arg->set_min_uint64(0);
        d2_arg->set_max_uint64(100);
    }

    // Only firmware that latches the trip handles CLEAR_WATCHDOG_TRIP; on older
    // firmware SET_WATCHDOG still clears it and the op must not be sent.
    if ((flags & RLHT_CAP_CMD_WATCHDOG) != 0u && (flags & RLHT_CAP_CLEAR_WATCHDOG_TRIP) != 0u) {
        // CATEGORY_CONFIG on purpose: CATEGORY_ACTUATE would put it into the
        // runtime's e-stop Zero ladder, which refuses no-arg functions and would
        // then count it as an uncovered actuator. Clearing a trip is an operator
        // acknowledgement, not something a safe-state ladder should drive.
        add_function(caps, 7, "clear_watchdog_trip", kClearTripDescription, CAT_CONFIG);
    }
    // CATEGORY_CONFIG, for the same reason as the trip clear.
    if ((flags & RLHT_CAP_FAULTS) != 0u) {
        add_function(caps, 8, "clear_faults", kClearFaultsDescription, CAT_CONFIG);
    }
    // SET_PID_PCT (bread-crumbs-contracts#92): gains in percent of the relay period, so
    // a gain means the same share of the period at any period. Only where
    // advertised; whichever of the two SET_PIDs came last sets the gains.
    if ((flags & RLHT_CAP_PID_PERCENT) != 0u) {
        auto *pct = add_function(caps, 10, "set_pid_pct_x100",
                                 "Set RLHT PID gains in percent of the relay period, encoded x100: gain = value / "
                                 "100, 0 to 655.35; kp in %/C, ki in %/(C s), kd in % s/C. The firmware keeps them "
                                 "across a period change.",
                                 CAT_CONFIG);
        for (const auto &[name, description] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"kp1_x100", "Channel 1 proportional gain, % of the period per C, x100."},
                 {"ki1_x100", "Channel 1 integral gain, % of the period per (C s), x100."},
                 {"kd1_x100", "Channel 1 derivative gain, % of the period s per C, x100."},
                 {"kp2_x100", "Channel 2 proportional gain, % of the period per C, x100."},
                 {"ki2_x100", "Channel 2 integral gain, % of the period per (C s), x100."},
                 {"kd2_x100", "Channel 2 derivative gain, % of the period s per C, x100."}}) {
            auto *gain = add_arg(*pct, name, VT_UINT64, description, true);
            gain->set_min_uint64(0);
            gain->set_max_uint64(UINT16_MAX);
        }
    }

    add_signal(caps, "mode", "Current RLHT control mode.", VT_STRING);
    add_signal(caps, "t1_c", "Channel 1 measured temperature.", VT_DOUBLE, "C");
    add_signal(caps, "t2_c", "Channel 2 measured temperature.", VT_DOUBLE, "C");
    add_signal(caps, "setpoint1_c", "Channel 1 target temperature.", VT_DOUBLE, "C");
    add_signal(caps, "setpoint2_c", "Channel 2 target temperature.", VT_DOUBLE, "C");
    add_signal(caps, "period1_ms", "Relay 1 control period.", VT_UINT64, "ms");
    add_signal(caps, "period2_ms", "Relay 2 control period.", VT_UINT64, "ms");
    // Read from the same GET_STATE reply as the signals above (#222).
    add_signal(caps, "on1_ms", "Relay 1 on-time per control period.", VT_UINT64, "ms");
    add_signal(caps, "on2_ms", "Relay 2 on-time per control period.", VT_UINT64, "ms");
    add_signal(caps, "channel1_thermocouple", "The thermocouple (1 or 2) channel 1's closed loop follows.", VT_UINT64);
    add_signal(caps, "channel2_thermocouple", "The thermocouple (1 or 2) channel 2's closed loop follows.", VT_UINT64);
    add_signal(caps, "relay1_on", "Relay 1 state derived from RLHT flags.", VT_BOOL);
    add_signal(caps, "relay2_on", "Relay 2 state derived from RLHT flags.", VT_BOOL);
    add_signal(caps, "estop", "Emergency stop state derived from RLHT flags.", VT_BOOL);
    if ((flags & RLHT_CAP_ESTOP_COUNT) != 0u) {
        add_signal(caps, "estop_count", "Hardware e-stop presses since boot, wrapping at 255.", VT_UINT64);
    }
    if ((flags & RLHT_CAP_FAULTS) != 0u) {
        add_signal(caps, "faults", kFaultsSignalDescription, VT_UINT64);
    }

    return caps;
}

constexpr const char *kDcmtPositionPidDescription =
    "Set the DCMT position-loop PID gains, encoded x1000: gain = value / 1000, 0 to 65.535. The speed loop "
    "keeps its gains; tune it with set_speed_pid_x1000 where offered.";
constexpr const char *kDcmtSpeedPidDescription =
    "Set the DCMT speed-loop gains, encoded x1000: gain = value / 1000, 0 to 65.535. The speed loop is a PI "
    "on PWM: kp is PWM per RPM of speed error, ki PWM per RPM-second, and kd is accepted and ignored (DCMT "
    "module major 3). The position loop keeps its gains.";

void add_dcmt_pid_function(CapabilitySet &caps, uint32_t function_id, const std::string &name,
                           const std::string &description) {
    auto *set_pid = add_function(caps, function_id, name, description, CAT_CONFIG);
    for (const auto &[arg_name, arg_description] : {
             std::pair{"kp1_x1000", "Motor 1 proportional gain x1000."},
             std::pair{"ki1_x1000", "Motor 1 integral gain x1000."},
             std::pair{"kd1_x1000", "Motor 1 derivative gain x1000."},
             std::pair{"kp2_x1000", "Motor 2 proportional gain x1000."},
             std::pair{"ki2_x1000", "Motor 2 integral gain x1000."},
             std::pair{"kd2_x1000", "Motor 2 derivative gain x1000."},
         }) {
        auto *arg = add_arg(*set_pid, arg_name, VT_UINT64, arg_description, true);
        arg->set_min_uint64(0);
        arg->set_max_uint64(UINT16_MAX);
    }
}

CapabilitySet build_dcmt_capabilities(uint32_t flags) {
    CapabilitySet caps;

    if ((flags & DCMT_CAP_OPEN_LOOP_CONTROL) != 0u) {
        auto *set_open_loop = add_function(caps, 1, "set_open_loop", "Set DCMT open-loop PWM values.", CAT_ACTUATE);
        auto *m1_arg = add_arg(*set_open_loop, "motor1_pwm", VT_INT64, "Motor 1 PWM command.", true);
        m1_arg->set_min_int64(-255);
        m1_arg->set_max_int64(255);
        auto *m2_arg = add_arg(*set_open_loop, "motor2_pwm", VT_INT64, "Motor 2 PWM command.", true);
        m2_arg->set_min_int64(-255);
        m2_arg->set_max_int64(255);
    }

    if ((flags & DCMT_CAP_BRAKE_CONTROL) != 0u) {
        auto *set_brake = add_function(caps, 2, "set_brake", "Set DCMT brake outputs.", CAT_ACTUATE);
        add_arg(*set_brake, "motor1_brake", VT_BOOL, "Motor 1 brake state.", true);
        add_arg(*set_brake, "motor2_brake", VT_BOOL, "Motor 2 brake state.", true);
    }

    // Module major 5: a motor may run a closed loop only where the firmware
    // has the loop and that motor's header is built as an encoder.
    const auto loop_for = [&](uint32_t loop, uint32_t encoder) {
        return (flags & loop) != 0u && (flags & encoder) != 0u;
    };
    const bool position1 = loop_for(DCMT_CAP_CLOSED_LOOP_POSITION, DCMT_CAP_ENCODER_M1);
    const bool position2 = loop_for(DCMT_CAP_CLOSED_LOOP_POSITION, DCMT_CAP_ENCODER_M2);
    const bool speed1 = loop_for(DCMT_CAP_CLOSED_LOOP_SPEED, DCMT_CAP_ENCODER_M1);
    const bool speed2 = loop_for(DCMT_CAP_CLOSED_LOOP_SPEED, DCMT_CAP_ENCODER_M2);
    const bool any_position = position1 || position2;
    const bool any_speed = speed1 || speed2;

    const auto add_mode_arg = [](auto &function, const char *name, const char *what, bool position, bool speed) {
        std::vector<std::string> modes{"open_loop"};
        if (position) modes.emplace_back("closed_position");
        if (speed) modes.emplace_back("closed_speed");
        std::string list = modes[0];
        for (std::size_t k = 1; k < modes.size(); ++k) {
            list += (k + 1 == modes.size() ? " or " : ", ") + modes[k];
        }
        auto *arg = add_arg(function, name, VT_STRING, std::format("{}: {}.", what, list), true);
        for (const auto &value : modes) {
            arg->add_allowed_values(value);
        }
    };
    if ((flags & DCMT_CAP_OPEN_LOOP_CONTROL) != 0u || any_position || any_speed) {
        // Both motors to one mode: the modes both motors can run, which the
        // runtime enforces as allowed_values.
        auto *set_mode = add_function(caps, 3, "set_mode", "Set both DCMT motors to one control mode.", CAT_CONFIG);
        add_mode_arg(*set_mode, "mode", "Both motors' mode", position1 && position2, speed1 && speed2);
    }
    if (any_position || any_speed) {
        // One mode per motor (module major 5), offered where a motor can
        // close a loop: each argument lists that motor's modes.
        auto *set_motor_modes =
            add_function(caps, 9, "set_motor_modes", "Set each DCMT motor's control mode.", CAT_CONFIG);
        add_mode_arg(*set_motor_modes, "motor1_mode", "Motor 1's mode", position1, speed1);
        add_mode_arg(*set_motor_modes, "motor2_mode", "Motor 2's mode", position2, speed2);
    }

    if (any_position || any_speed) {
        auto *set_setpoint = add_function(caps, 4, "set_setpoint", "Set one loop's DCMT control targets.", CAT_CONFIG);
        // The 9-byte SET_SETPOINT (module major 4) writes the named loop's
        // setpoints only: position targets in encoder counts within
        // +/-DCMT_POSITION_TARGET_MAX, speed targets in RPM within
        // +/-DCMT_SPEED_TARGET_MAX, which the adapter checks per loop.
        const bool position = any_position;
        const bool speed = any_speed;
        auto *loop = add_arg(*set_setpoint, "loop", VT_STRING,
                             position && speed ? "Which loop's setpoints to write: position or speed."
                             : position        ? "Which loop's setpoints to write: position."
                                               : "Which loop's setpoints to write: speed.",
                             true);
        if (position) loop->add_allowed_values("position");
        if (speed) loop->add_allowed_values("speed");
        const int64_t max = position ? DCMT_POSITION_TARGET_MAX : DCMT_SPEED_TARGET_MAX;
        for (const char *name : {"motor1_target", "motor2_target"}) {
            auto *target = add_arg(*set_setpoint, name, VT_INT64,
                                   std::format("Motor {} target: encoder counts (position, within +/-{}) or RPM "
                                               "(speed, within +/-{}).",
                                               name[5], DCMT_POSITION_TARGET_MAX, DCMT_SPEED_TARGET_MAX),
                                   true);
            target->set_min_int64(-max);
            target->set_max_int64(max);
        }
    }

    if ((flags & DCMT_CAP_PID_TUNING) != 0u && (any_position || any_speed)) {
        if (any_position) {
            add_dcmt_pid_function(caps, 5, "set_pid_x1000", kDcmtPositionPidDescription);
        }
        // The speed loop is tuned separately and only where a motor can run it.
        if (any_speed) {
            add_dcmt_pid_function(caps, 7, "set_speed_pid_x1000", kDcmtSpeedPidDescription);
        }
    }

    // The speed loop's per-motor feedforward (SET_SPEED_FF, contracts 0.14),
    // where the firmware has it and a motor can run the speed loop. The firmware
    // keeps it in RAM only, so a controller sends it after each boot.
    if ((flags & DCMT_CAP_SPEED_FEEDFORWARD) != 0u && any_speed) {
        auto *ff = add_function(caps, 10, "set_speed_ff",
                                "Set the speed loop's feedforward per motor: pwm = sign(target) x static + "
                                "target / rpm_per_pwm + a PI trim bounded to +-trim. The firmware keeps it in "
                                "RAM only: send it again after every boot.",
                                CAT_CONFIG);
        for (const char *motor : {"1", "2"}) {
            auto *stat = add_arg(*ff, std::format("static{}", motor), VT_UINT64,
                                 std::format("Motor {} static PWM, 0 to 255.", motor), true);
            stat->set_min_uint64(0);
            stat->set_max_uint64(UINT8_MAX);
            auto *slope = add_arg(*ff, std::format("rpm_per_pwm{}_x1000", motor), VT_UINT64,
                                  std::format("Motor {} output RPM per PWM step above static, x1000 (0 is no "
                                              "speed term).",
                                              motor),
                                  true);
            slope->set_min_uint64(0);
            slope->set_max_uint64(UINT16_MAX);
            auto *trim =
                add_arg(*ff, std::format("trim{}", motor), VT_UINT64,
                        std::format("Motor {} bound on the PI trim, PWM, 0 to 255 (255 is no bound).", motor), true);
            trim->set_min_uint64(0);
            trim->set_max_uint64(UINT8_MAX);
        }
    }

    // Only firmware that latches the trip handles CLEAR_WATCHDOG_TRIP; on older
    // firmware SET_WATCHDOG still clears it and the op must not be sent.
    if ((flags & DCMT_CAP_CMD_WATCHDOG) != 0u && (flags & DCMT_CAP_CLEAR_WATCHDOG_TRIP) != 0u) {
        // CATEGORY_CONFIG, not ACTUATE: same reason as the RLHT clear above.
        add_function(caps, 6, "clear_watchdog_trip", kDcmtClearTripDescription, CAT_CONFIG);
    }
    if ((flags & DCMT_CAP_FAULTS) != 0u) {
        add_function(caps, 8, "clear_faults", kClearFaultsDescription, CAT_CONFIG);
    }

    add_signal(caps, "mode", "Both motors' control mode while they share one, else mixed.", VT_STRING);
    add_signal(caps, "motor1_mode", "Motor 1 control mode.", VT_STRING);
    add_signal(caps, "motor2_mode", "Motor 2 control mode.", VT_STRING);
    add_signal(caps, "motor1_target", "Motor 1 target value.", VT_INT64);
    add_signal(caps, "motor2_target", "Motor 2 target value.", VT_INT64);
    // Open loop has no measurement to report: a stalled or unplugged motor
    // reads the same PWM as a turning one.
    for (const int motor : {1, 2}) {
        add_signal(caps, std::format("motor{}_value", motor),
                   std::format("Motor {}: in open loop, the PWM the board applies, which does not show that the "
                               "motor turns; in closed loop, the encoder position or speed.",
                               motor),
                   VT_INT64);
    }
    add_signal(caps, "motor1_brake", "Motor 1 brake state.", VT_BOOL);
    add_signal(caps, "motor2_brake", "Motor 2 brake state.", VT_BOOL);
    add_signal(caps, "estop", "Emergency stop state.", VT_BOOL);
    add_signal(caps, "estop_count", "Hardware e-stop presses since boot, wrapping at 255.", VT_UINT64);
    // Each motor's encoder count, in every mode (#217), on firmware whose
    // header for that motor is built as an encoder (contracts 0.14).
    for (const auto &[bit, id, motor] : {std::tuple{DCMT_CAP_ENCODER_M1, "motor1_position", 1},
                                         std::tuple{DCMT_CAP_ENCODER_M2, "motor2_position", 2}}) {
        if ((flags & bit) != 0u) {
            add_signal(caps, id,
                       std::format("Motor {} encoder count, in every mode. It wraps modulo 2^32: take the "
                                   "difference between reads as int32.",
                                   motor),
                       VT_INT64);
        }
    }
    // Analog inputs (contracts 0.12, #217): raw counts, converted by whoever
    // reads them. A pin not built as analog reads with QUALITY_UNKNOWN.
    if ((flags & DCMT_CAP_INPUTS) != 0u) {
        for (const char *pin : {"p1a", "p1b", "p2a", "p2b"}) {
            add_signal(caps, std::string("input_") + pin,
                       std::format("Port {} pin {} averaged ADC counts, raw: a fraction counts / 2^input_adc_bits of "
                                   "the ADC reference, the board's supply rail. QUALITY_UNKNOWN when the pin is not an "
                                   "analog input or has no reading yet.",
                                   pin[1], pin[2]),
                       VT_UINT64);
        }
        add_signal(caps, "input_adc_bits", "The ADC resolution the input counts are in, in bits.", VT_UINT64);
    }
    if ((flags & DCMT_CAP_FAULTS) != 0u) {
        add_signal(caps, "faults", kFaultsSignalDescription, VT_UINT64);
    }

    return caps;
}

CapabilitySet build_capabilities(DeviceType type, uint32_t flags) {
    switch (type) {
        case DeviceType::Rlht:
            return build_rlht_capabilities(flags);
        case DeviceType::Dcmt:
            return build_dcmt_capabilities(flags);
    }

    return CapabilitySet{};
}

std::string generated_label(DeviceType type, int address) {
    const std::string type_name = type == DeviceType::Rlht ? "RLHT" : "DCMT";
    return type_name + " " + format_i2c_address(address);
}

std::string generated_id(DeviceType type, int index) {
    const std::string prefix = type == DeviceType::Rlht ? "rlht" : "dcmt";
    return prefix + std::to_string(index);
}

CapabilityProfile normalize_capability_profile(DeviceType type, CapabilityProfile profile) {
    if (profile.source == CapabilitySource::BaselineFallback) {
        const CapabilityProfile baseline = make_baseline_capability_profile(type);
        if (profile.schema == 0) {
            profile.schema = baseline.schema;
        }
        if (profile.level == 0) {
            profile.level = baseline.level;
        }
        if (profile.flags == 0) {
            profile.flags = baseline.flags;
        }
    }
    if (profile.source == CapabilitySource::Seeded) {
        const CapabilityProfile seeded = make_seeded_capability_profile(type);
        if (profile.schema == 0) {
            profile.schema = seeded.schema;
        }
        if (profile.level == 0) {
            profile.level = seeded.level;
        }
        if (profile.flags == 0) {
            profile.flags = seeded.flags;
        }
    }
    return profile;
}

std::optional<std::size_t> find_config_match_by_address(const ProviderConfig &config, int address) {
    for (std::size_t i = 0; i < config.devices.size(); ++i) {
        if (config.devices[i].address == address) {
            return i;
        }
    }
    return std::nullopt;
}

InventoryDevice build_device(const ProviderConfig &config, const ProbeRecord &probe, DeviceType type,
                             InventorySource source, bool expected, const std::string &device_id,
                             const std::string &label) {
    InventoryDevice device;
    const std::string formatted_address = format_i2c_address(probe.address);
    device.type = type;
    device.address = probe.address;
    device.source = source;
    device.expected = expected;
    device.version = probe.version;
    device.capability_profile = normalize_capability_profile(type, probe.capability_profile);

    device.descriptor.set_device_id(device_id);
    // [§5.1] Fixed provider identity, matching Hello — not config.provider_name
    // (which could diverge from Hello's name).
    device.descriptor.set_provider_name(kProviderName);
    device.descriptor.set_label(label);
    device.descriptor.set_address(formatted_address);
    device.descriptor.set_type_id(provider_type_id(type));
    device.descriptor.set_type_version(
        std::to_string(device.version.module_major == 0 ? 1 : static_cast<int>(device.version.module_major)));
    // The bus address this device owns, as opaque claims the runtime checks
    // for uniqueness across providers (anolis#318); the SDK spells the keys so
    // every provider on the bus agrees. claim_keys adds the key for the
    // resolved bus path when it differs, so two names for one adapter collide
    // (bread#225).
    for (const auto &key :
         anolis::provider_sdk::i2c::claim_keys(config.bus_path, static_cast<unsigned int>(probe.address))) {
        anolis::provider_sdk::add_claim(device.descriptor, key);
    }
    device.descriptor.mutable_tags()->insert({"family", "bread"});
    device.descriptor.mutable_tags()->insert({"inventory", to_string(source)});
    device.descriptor.mutable_tags()->insert({"contract", bread_contract_name(type)});
    device.descriptor.mutable_tags()->insert({"caps_source", to_string(device.capability_profile.source)});
    device.descriptor.mutable_tags()->insert({"caps_level", std::to_string(device.capability_profile.level)});
    device.descriptor.mutable_tags()->insert({"caps_flags", format_u32_hex(device.capability_profile.flags)});
    device.descriptor.mutable_tags()->insert({"expected", expected ? "true" : "false"});
    device.descriptor.mutable_tags()->insert({"compatibility", "supported"});
    device.descriptor.mutable_tags()->insert({"crumbs_version", format_crumbs_version(device.version.crumbs_version)});
    device.descriptor.mutable_tags()->insert({"module_version", format_module_version(device.version)});

    device.capabilities = build_capabilities(type, device.capability_profile.flags);
    return device;
}

}  // namespace

CapabilityProfile make_baseline_capability_profile(DeviceType type) {
    CapabilityProfile profile;
    profile.schema = BREAD_CAPS_SCHEMA_V1;
    profile.source = CapabilitySource::BaselineFallback;

    switch (type) {
        case DeviceType::Rlht:
            profile.level = RLHT_CAP_LEVEL_1;
            profile.flags = RLHT_CAP_BASELINE_FLAGS;
            break;
        case DeviceType::Dcmt:
            profile.level = DCMT_CAP_LEVEL_1;
            profile.flags = DCMT_CAP_BASELINE_FLAGS;
            break;
    }

    return profile;
}

CapabilityProfile make_seeded_capability_profile(DeviceType type) {
    CapabilityProfile profile;
    profile.schema = BREAD_CAPS_SCHEMA_V1;
    profile.source = CapabilitySource::Seeded;

    switch (type) {
        case DeviceType::Rlht:
            profile.level = RLHT_CAP_LEVEL_1;
            // What Slice_RLHT main advertises (rlht_handlers.cpp GET_CAPS),
            // less RLHT_CAP_ESTOP_COUNT: the canned bus's 19-byte GET_STATE
            // carries no estop count. So the mock
            // offers clear_watchdog_trip, clear_faults, set_pid_x1000 and
            // set_pid_pct_x100 (ids 1..10, as conformance's per-type
            // numbering wants), and FAULTS comes with REFUSES as the contracts
            // require.
            profile.flags = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_CMD_WATCHDOG | RLHT_CAP_CLEAR_WATCHDOG_TRIP |
                            RLHT_CAP_REFUSES | RLHT_CAP_ESTOP_HOLD | RLHT_CAP_SETPOINT_LIMITS | RLHT_CAP_FAULTS |
                            RLHT_CAP_WATCHDOG_LEASE | RLHT_CAP_PID_X1000 | RLHT_CAP_PID_PERCENT;
            break;
        case DeviceType::Dcmt:
            profile.level = DCMT_CAP_LEVEL_3;
            profile.flags = DCMT_CAP_OPEN_LOOP_CONTROL | DCMT_CAP_BRAKE_CONTROL | DCMT_CAP_CLOSED_LOOP_POSITION |
                            DCMT_CAP_CLOSED_LOOP_SPEED | DCMT_CAP_PID_TUNING | DCMT_CAP_CMD_WATCHDOG |
                            DCMT_CAP_CLEAR_WATCHDOG_TRIP | DCMT_CAP_WATCHDOG_LEASE | DCMT_CAP_FAULTS |
                            DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2 | DCMT_CAP_SPEED_FEEDFORWARD;
            break;
    }

    return profile;
}

std::vector<ProbeRecord> build_seed_probes(const ProviderConfig &config) {
    std::vector<ProbeRecord> probes;
    probes.reserve(config.devices.size());

    for (const DeviceSpec &spec : config.devices) {
        ProbeRecord probe;
        probe.address = spec.address;
        probe.type_id = bread_type_id(spec.type);
        probe.status = ProbeStatus::Supported;
        probe.version.crumbs_version = CRUMBS_VERSION;
        switch (spec.type) {
            // NOLINTNEXTLINE(bugprone-branch-clone): RLHT/DCMT are distinct device types.
            case DeviceType::Rlht:
                probe.version.module_major = RLHT_MODULE_VER_MAJOR;
                probe.version.module_minor = RLHT_MODULE_VER_MINOR;
                probe.version.module_patch = RLHT_MODULE_VER_PATCH;
                break;
            case DeviceType::Dcmt:
                probe.version.module_major = DCMT_MODULE_VER_MAJOR;
                probe.version.module_minor = DCMT_MODULE_VER_MINOR;
                probe.version.module_patch = DCMT_MODULE_VER_PATCH;
                break;
        }
        probe.capability_profile = make_seeded_capability_profile(spec.type);
        probe.detail = "config-seeded";
        probes.push_back(probe);
    }

    return probes;
}

InventoryBuildResult build_inventory_from_probes(const ProviderConfig &config, const std::vector<ProbeRecord> &probes,
                                                 InventorySource source) {
    std::vector<ProbeRecord> sorted_probes = probes;
    std::sort(sorted_probes.begin(), sorted_probes.end(), [](const ProbeRecord &lhs, const ProbeRecord &rhs) {
        return std::tie(lhs.address, lhs.type_id) < std::tie(rhs.address, rhs.type_id);
    });

    InventoryBuildResult result;
    std::vector<bool> matched(config.devices.size(), false);
    int rlht_index = 0;
    int dcmt_index = 0;

    for (ProbeRecord probe : sorted_probes) {
        DeviceType type = DeviceType::Rlht;
        if (probe.status != ProbeStatus::Supported) {
            result.unsupported_probes.push_back(std::move(probe));
            continue;
        }
        if (!try_parse_bread_type(probe.type_id, type)) {
            probe.status = ProbeStatus::UnsupportedType;
            if (probe.detail.empty()) {
                probe.detail = "unsupported BREAD type id";
            }
            result.unsupported_probes.push_back(std::move(probe));
            continue;
        }

        // Matching is address-first: a configured entry at the same address
        // provides the stable device ID/label and marks the device as expected.
        // Unmatched supported probes still become inventory entries with
        // generated IDs so scan mode can surface extra hardware.
        const auto match_index = find_config_match_by_address(config, probe.address);
        bool expected = false;
        std::string device_id;
        std::string label;

        int *type_counter = type == DeviceType::Rlht ? &rlht_index : &dcmt_index;

        if (match_index.has_value()) {
            const DeviceSpec &spec = config.devices[*match_index];
            if (spec.type != type) {
                probe.status = ProbeStatus::TypeMismatch;
                probe.detail = "configured type '" + to_string(spec.type) + "' does not match probed type '" +
                               to_string(type) + "'";
                result.unsupported_probes.push_back(std::move(probe));
                continue;
            }
            expected = true;
            matched[*match_index] = true;
            device_id = spec.id;
            label = spec.label.empty() ? generated_label(type, probe.address) : spec.label;
            *type_counter += 1;
        } else {
            const int generated_index = *type_counter;
            *type_counter += 1;
            device_id = generated_id(type, generated_index);
            label = generated_label(type, probe.address);
        }

        probe.capability_profile = normalize_capability_profile(type, probe.capability_profile);
        result.supported_devices.push_back(build_device(config, probe, type, source, expected, device_id, label));
        if (match_index.has_value()) {
            InventoryDevice &added = result.supported_devices.back();
            const DeviceSpec &spec = config.devices[*match_index];
            added.command_watchdog_ms = spec.command_watchdog_ms;
            added.command_watchdog_lease = spec.command_watchdog_lease;
            // No encoders: drop the closed loops, their tuning and the encoder
            // counts (#179). The
            // capability profile and its caps_flags tag keep what the firmware
            // advertised; only the offered functions change.
            if (type == DeviceType::Dcmt && !spec.encoders) {
                constexpr uint32_t kEncoderCaps = DCMT_CAP_CLOSED_LOOP_POSITION | DCMT_CAP_CLOSED_LOOP_SPEED |
                                                  DCMT_CAP_PID_TUNING | DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2;
                added.encoders = false;
                added.capabilities = build_capabilities(type, added.capability_profile.flags & ~kEncoderCaps);
            }
        }
    }

    for (std::size_t i = 0; i < config.devices.size(); ++i) {
        if (matched[i]) {
            continue;
        }
        result.missing_expected_ids.push_back(config.devices[i].id);
        // When the configured address was probed and failed, carry the probe
        // failure into the missing-device report so health output can say WHY
        // the device is absent instead of the generic "not found" (#104).
        for (const ProbeRecord &probe : result.unsupported_probes) {
            if (probe.address == config.devices[i].address) {
                result.missing_expected_details[config.devices[i].id] =
                    "probe failed (" + to_string(probe.status) + "): " + probe.detail;
                break;
            }
        }
    }

    return result;
}

std::vector<InventoryDevice> build_seed_inventory(const ProviderConfig &config) {
    // No-hardware builds intentionally reuse the same probe-to-inventory path
    // so seeded and live inventory behave as similarly as possible.
    return build_inventory_from_probes(config, build_seed_probes(config), InventorySource::ConfigSeeded)
        .supported_devices;
}

void add_module_version_metric(const InventoryDevice &device, std::map<std::string, std::string> &metrics) {
    if (device.source == InventorySource::ConfigSeeded) {
        return;
    }
    metrics["module_version"] = format_module_version(device.version);
}

std::string to_string(InventorySource source) {
    switch (source) {
        case InventorySource::ConfigSeeded:
            return "config_seeded";
        case InventorySource::Manual:
            return "manual";
        case InventorySource::Discovered:
            return "discovered";
    }

    return "unknown";
}

std::string to_string(CapabilitySource source) {
    switch (source) {
        case CapabilitySource::Seeded:
            return "seeded";
        case CapabilitySource::Queried:
            return "queried";
        case CapabilitySource::BaselineFallback:
            return "baseline_fallback";
    }

    return "unknown";
}

const InventoryDevice *find_device(const std::vector<InventoryDevice> &devices, const std::string &device_id) {
    for (const InventoryDevice &device : devices) {
        if (device.descriptor.device_id() == device_id) {
            return &device;
        }
    }
    return nullptr;
}

bool signal_exists(const InventoryDevice &device, const std::string &signal_id) {
    for (const auto &signal : device.capabilities.signals()) {
        if (signal.signal_id() == signal_id) {
            return true;
        }
    }
    return false;
}

bool function_exists(const InventoryDevice &device, uint32_t function_id, const std::string &function_name) {
    for (const auto &function : device.capabilities.functions()) {
        const bool id_match = function_id != 0 && function.function_id() == function_id;
        const bool name_match = !function_name.empty() && function.name() == function_name;
        if (id_match || name_match) {
            return true;
        }
    }
    return false;
}

}  // namespace anolis_provider_bread::inventory
