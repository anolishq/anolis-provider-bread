#include "devices/dcmt/dcmt_adapter.hpp"

#include <gtest/gtest.h>

#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "core/runtime_state.hpp"
#include "crumbs/session.hpp"
#include "devices/common/inventory.hpp"

extern "C" {
#include <bread/bread_faults.h>
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
}

namespace anolis_provider_bread::dcmt {
namespace {

// ---------------------------------------------------------------------------
// Minimal scripted transport (same pattern as rlht_adapter_test).
// ---------------------------------------------------------------------------

class AdapterTestTransport final : public crumbs::Transport {
public:
    std::vector<std::pair<uint8_t, crumbs::RawFrame>> sent_frames;
    std::map<uint8_t, crumbs::RawFrame> read_replies;
    crumbs::SessionErrorCode read_error = crumbs::SessionErrorCode::Ok;
    crumbs::SessionErrorCode send_error = crumbs::SessionErrorCode::Ok;

    crumbs::SessionStatus open(const crumbs::SessionOptions &) override {
        open_ = true;
        return crumbs::SessionStatus::success();
    }
    void close() noexcept override { open_ = false; }
    bool is_open() const override { return open_; }
    void delay_us(uint32_t) override {}
    crumbs::SessionStatus scan(const crumbs::ScanOptions &, std::vector<crumbs::ScanResult> &) override {
        return crumbs::SessionStatus::success();
    }

    crumbs::SessionStatus send(uint8_t address, const crumbs::RawFrame &frame) override {
        sent_frames.push_back({address, frame});
        if (frame.opcode == crumbs::kSetReplyOpcode && !frame.payload.empty()) {
            pending_opcode_ = frame.payload[0];
        }
        if (send_error != crumbs::SessionErrorCode::Ok) {
            return crumbs::SessionStatus::failure(send_error, "scripted send error");
        }
        return crumbs::SessionStatus::success();
    }

    crumbs::SessionStatus read(uint8_t, crumbs::RawFrame &out, uint32_t) override {
        if (read_error != crumbs::SessionErrorCode::Ok) {
            return crumbs::SessionStatus::failure(read_error, "scripted read error");
        }
        const auto it = read_replies.find(pending_opcode_);
        if (it == read_replies.end()) {
            return crumbs::SessionStatus::failure(crumbs::SessionErrorCode::ReadFailed, "no scripted reply for opcode");
        }
        out = it->second;
        return crumbs::SessionStatus::success();
    }

private:
    bool open_ = false;
    uint8_t pending_opcode_ = 0;
};

// ---------------------------------------------------------------------------
// Payload builders
// ---------------------------------------------------------------------------

static void append_u32_le(std::vector<uint8_t> &p, uint32_t v) {
    append_u16_le(p, static_cast<uint16_t>(v & 0xFFFFu));
    append_u16_le(p, static_cast<uint16_t>(v >> 16));
}

// The 20-byte module-major-5 GET_STATE: both motors in `mode` unless
// `mode2` names motor 2's. `sp1`/`sp2` are kept for the
// callers' readability but are not on the wire: the setpoints are in
// GET_SETPOINTS (script_setpoints_reply). `brakes` bit 0/1 and `estop` map to
// DCMT_FLAG_BRAKE1/BRAKE2 and DCMT_FLAG_ESTOP.
static std::vector<uint8_t> make_state_payload(uint8_t mode, int16_t m1_pwm, int16_t m2_pwm, int16_t /*sp1*/,
                                               int16_t /*sp2*/, int32_t pos1, int32_t pos2, int16_t spd1, int16_t spd2,
                                               uint8_t brakes, uint8_t estop, uint8_t estop_count = 0, int mode2 = -1) {
    uint8_t flags = 0;
    if ((brakes & 0x01u) != 0u) flags |= DCMT_FLAG_BRAKE1;
    if ((brakes & 0x02u) != 0u) flags |= DCMT_FLAG_BRAKE2;
    if (estop != 0u) flags |= DCMT_FLAG_ESTOP;
    std::vector<uint8_t> p;
    append_u8(p, mode);
    append_u8(p, mode2 < 0 ? mode : static_cast<uint8_t>(mode2));
    append_u8(p, flags);
    append_i16_le(p, m1_pwm);
    append_i16_le(p, m2_pwm);
    append_u32_le(p, static_cast<uint32_t>(pos1));
    append_u32_le(p, static_cast<uint32_t>(pos2));
    append_i16_le(p, spd1);
    append_i16_le(p, spd2);
    append_u8(p, estop_count);
    return p;
}

static std::vector<uint8_t> make_setpoints_payload(int32_t pos_sp1, int32_t pos_sp2, int16_t spd_sp1, int16_t spd_sp2) {
    std::vector<uint8_t> p;
    append_u32_le(p, static_cast<uint32_t>(pos_sp1));
    append_u32_le(p, static_cast<uint32_t>(pos_sp2));
    append_i16_le(p, spd_sp1);
    append_i16_le(p, spd_sp2);
    return p;
}

static std::vector<uint8_t> make_open_loop_payload(int16_t m1_pwm, int16_t m2_pwm, uint8_t brakes, uint8_t estop) {
    return make_state_payload(DCMT_MODE_OPEN_LOOP, m1_pwm, m2_pwm, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                              BREAD_INVALID_I16, BREAD_INVALID_I16, brakes, estop);
}

static std::vector<uint8_t> make_closed_position_payload(int16_t sp1, int16_t sp2, int32_t pos1, int32_t pos2,
                                                         uint8_t brakes, uint8_t estop) {
    return make_state_payload(DCMT_MODE_CLOSED_POSITION, 0, 0, sp1, sp2, pos1, pos2, BREAD_INVALID_I16,
                              BREAD_INVALID_I16, brakes, estop);
}

static std::vector<uint8_t> make_closed_speed_payload(int16_t sp1, int16_t sp2, int16_t spd1, int16_t spd2,
                                                      uint8_t brakes, uint8_t estop) {
    return make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, 0, sp1, sp2, 0, 0, spd1, spd2, brakes, estop);
}

// The first frame sent with `opcode`, or null: a motor command reads the
// board's state before it sends, so the SET is not always the first frame.
const crumbs::RawFrame *sent_with_opcode(const AdapterTestTransport &transport, uint8_t opcode) {
    for (const auto &[address, frame] : transport.sent_frames) {
        if (frame.opcode == opcode) {
            return &frame;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------

struct DcmtAdapterTest : public ::testing::Test {
    AdapterTestTransport transport;
    crumbs::Session session{transport, [] {
                                crumbs::SessionOptions opts;
                                opts.bus_path = "/dev/i2c-test";
                                return opts;
                            }()};

    inventory::InventoryDevice device;

    void SetUp() override {
        forget_setpoints();
        ASSERT_TRUE(session.open().ok());
        device.address = 0x09;
        device.type = DeviceType::Dcmt;
    }

    void script_state_reply(std::vector<uint8_t> payload) {
        transport.read_replies[DCMT_OP_GET_STATE] =
            crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_STATE, std::move(payload)};
    }

    void script_setpoints_reply(int32_t pos_sp1, int32_t pos_sp2, int16_t spd_sp1, int16_t spd_sp2) {
        transport.read_replies[DCMT_OP_GET_SETPOINTS] = crumbs::RawFrame{
            DCMT_TYPE_ID, DCMT_OP_GET_SETPOINTS, make_setpoints_payload(pos_sp1, pos_sp2, spd_sp1, spd_sp2)};
    }

    static ValueMap make_args(std::initializer_list<std::pair<std::string, anolis::deviceprovider::v1::Value>> pairs) {
        ValueMap m;
        for (const auto &kv : pairs) {
            m[kv.first] = kv.second;
        }
        return m;
    }
};

// ---------------------------------------------------------------------------
// read_signals — open-loop layout
// ---------------------------------------------------------------------------

TEST_F(DcmtAdapterTest, ReadSignals_OpenLoop_ReturnsAllSignals) {
    // pwm1=200, pwm2=-150, brakes=motor1 on, estop=0
    script_state_reply(make_open_loop_payload(200, -150, 0x01, 0x00));

    // Request the full surface explicitly to verify every field decodes (the
    // default set is curated; see ReadSignals_DefaultSet_IsCuratedSubset).
    const auto result = read_signals(session, device,
                                     {"mode", "motor1_target", "motor2_target", "motor1_value", "motor2_value",
                                      "motor1_brake", "motor2_brake", "estop"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 8u);

    const auto find = [&](const std::string &id) -> const anolis::deviceprovider::v1::SignalValue * {
        for (const auto &sv : result.values) {
            if (sv.signal_id() == id) return &sv;
        }
        return nullptr;
    };

    const auto *mode_sv = find("mode");
    ASSERT_NE(mode_sv, nullptr);
    EXPECT_EQ(mode_sv->value().string_value(), "open_loop");

    const auto *tgt1_sv = find("motor1_target");
    ASSERT_NE(tgt1_sv, nullptr);
    EXPECT_EQ(tgt1_sv->value().int64_value(), 200);

    const auto *tgt2_sv = find("motor2_target");
    ASSERT_NE(tgt2_sv, nullptr);
    EXPECT_EQ(tgt2_sv->value().int64_value(), -150);

    // In open-loop: value mirrors the PWM output.
    const auto *val1_sv = find("motor1_value");
    ASSERT_NE(val1_sv, nullptr);
    EXPECT_EQ(val1_sv->value().int64_value(), 200);

    const auto *val2_sv = find("motor2_value");
    ASSERT_NE(val2_sv, nullptr);
    EXPECT_EQ(val2_sv->value().int64_value(), -150);

    const auto *brake1_sv = find("motor1_brake");
    ASSERT_NE(brake1_sv, nullptr);
    EXPECT_TRUE(brake1_sv->value().bool_value());

    const auto *brake2_sv = find("motor2_brake");
    ASSERT_NE(brake2_sv, nullptr);
    EXPECT_FALSE(brake2_sv->value().bool_value());

    const auto *estop_sv = find("estop");
    ASSERT_NE(estop_sv, nullptr);
    EXPECT_FALSE(estop_sv->value().bool_value());
}

TEST_F(DcmtAdapterTest, ReadSignals_ClosedPosition_EncoderFeedbackIsIndependent) {
    // target=1000, actual encoder reading=980, brakes off
    script_state_reply(make_closed_position_payload(1000, -1000, 980, -990, 0x00, 0x00));
    script_setpoints_reply(1000, -1000, 7, 7);

    const auto result =
        read_signals(session, device, {"mode", "motor1_target", "motor1_value", "motor2_target", "motor2_value"});

    ASSERT_TRUE(result.ok);

    const auto find = [&](const std::string &id) -> const anolis::deviceprovider::v1::SignalValue * {
        for (const auto &sv : result.values) {
            if (sv.signal_id() == id) return &sv;
        }
        return nullptr;
    };

    EXPECT_EQ(find("mode")->value().string_value(), "closed_position");
    EXPECT_EQ(find("motor1_target")->value().int64_value(), 1000);
    EXPECT_EQ(find("motor1_value")->value().int64_value(), 980);  // independent
    EXPECT_EQ(find("motor2_target")->value().int64_value(), -1000);
    EXPECT_EQ(find("motor2_value")->value().int64_value(), -990);
}

// Module major 4: GET_STATE carries no setpoints, so a closed-loop target
// comes from GET_SETPOINTS, cached as the contracts ask: reused while the
// mode and flags match and nothing failed, read afresh after a change, a
// successful call or an I/O failure. Open loop needs none.
TEST_F(DcmtAdapterTest, ReadSignals_ClosedLoopTargets_FromCachedGetSetpoints) {
    using anolis::deviceprovider::v1::SignalValue;
    const auto setpoint_queries = [&] {
        int n = 0;
        for (const auto &[address, frame] : transport.sent_frames) {
            n += frame.opcode == crumbs::kSetReplyOpcode && !frame.payload.empty() &&
                 frame.payload[0] == DCMT_OP_GET_SETPOINTS;
        }
        return n;
    };
    const std::vector<std::string> targets{"motor1_target", "motor2_target"};

    script_state_reply(make_open_loop_payload(120, -80, 0x00, 0x00));
    const auto open = read_signals(session, device, targets);
    ASSERT_TRUE(open.ok) << open.error_message;
    EXPECT_EQ(open.values.at(0).value().int64_value(), 120);
    EXPECT_EQ(setpoint_queries(), 0) << "open loop's target is the PWM";

    script_state_reply(make_closed_position_payload(0, 0, 70000, -70000, 0x00, 0x00));
    script_setpoints_reply(100000, -100000, 11, 22);
    const auto first = read_signals(session, device, {"motor1_target", "motor2_target", "motor1_value"});
    ASSERT_TRUE(first.ok) << first.error_message;
    EXPECT_EQ(first.values.at(0).value().int64_value(), 100000);
    EXPECT_EQ(first.values.at(1).value().int64_value(), -100000);
    EXPECT_EQ(first.values.at(0).quality(), SignalValue::QUALITY_OK);
    EXPECT_EQ(first.values.at(2).value().int64_value(), 70000) << "an i32 position";
    EXPECT_EQ(setpoint_queries(), 1);

    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), 1) << "the same mode and flags reuse the reply";

    // A brake, e-stop or fault flag: a hold moves the position setpoints
    // every pass with the flags unchanged, so nothing is reused while set.
    for (const auto &[brakes, estop] :
         std::initializer_list<std::pair<uint8_t, uint8_t>>{{0x01, 0}, {0x02, 0}, {0, 1}}) {
        SCOPED_TRACE(static_cast<int>(brakes) * 10 + estop);
        script_state_reply(make_closed_position_payload(0, 0, 70000, -70000, brakes, estop));
        const int held = setpoint_queries();
        ASSERT_TRUE(read_signals(session, device, targets).ok);
        ASSERT_TRUE(read_signals(session, device, targets).ok);
        EXPECT_EQ(setpoint_queries(), held + 2);
    }
    {
        std::vector<uint8_t> faulted = make_closed_position_payload(0, 0, 70000, -70000, 0x00, 0x00);
        faulted[2] = DCMT_FLAG_FAULT;  // [mode1][mode2][flags]
        script_state_reply(faulted);
        const int held = setpoint_queries();
        ASSERT_TRUE(read_signals(session, device, targets).ok);
        ASSERT_TRUE(read_signals(session, device, targets).ok);
        EXPECT_EQ(setpoint_queries(), held + 2) << "a latched fault";
    }
    // Back to clear flags: one query, then reuse.
    script_state_reply(make_closed_position_payload(0, 0, 70000, -70000, 0x00, 0x00));
    int n = setpoint_queries();
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), n + 1);

    // A successful call drops the cache.
    ASSERT_TRUE(call(session, device, 2u,
                     make_args({{"motor1_brake", make_bool_val(false)}, {"motor2_brake", make_bool_val(false)}}))
                    .ok);
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), n + 2);

    // Speed mode reads the speed setpoints, a mode change reading afresh.
    script_state_reply(make_closed_speed_payload(0, 0, 5, 6, 0x00, 0x00));
    const auto speed = read_signals(session, device, targets);
    ASSERT_TRUE(speed.ok) << speed.error_message;
    EXPECT_EQ(speed.values.at(0).value().int64_value(), 11);
    EXPECT_EQ(speed.values.at(1).value().int64_value(), 22);
    EXPECT_EQ(setpoint_queries(), n + 3);

    // Motor 2 alone changing mode (motor 1 still in speed) reads them afresh.
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, 40, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0, 5,
                                          BREAD_INVALID_I16, 0x00, 0x00, 0, DCMT_MODE_OPEN_LOOP));
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), n + 4) << "motor 2's mode is part of the key";

    // Motor 1 alone changing mode (motor 2 still open loop) reads them afresh.
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_POSITION, 0, 40, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          BREAD_INVALID_I16, BREAD_INVALID_I16, 0x00, 0x00, 0, DCMT_MODE_OPEN_LOOP));
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), n + 5) << "motor 1's mode is part of the key";

    // A failed query: UNKNOWN targets, a side query, so the address stays
    // unmarked and no recovery follows the next good read (#265).
    transport.read_replies.erase(DCMT_OP_GET_SETPOINTS);
    script_state_reply(make_closed_position_payload(0, 0, 0, 0, 0x00, 0x00));
    const auto failed = read_signals(session, device, targets);
    ASSERT_TRUE(failed.ok) << failed.error_message;
    for (const auto &value : failed.values) {
        EXPECT_EQ(value.quality(), SignalValue::QUALITY_UNKNOWN) << value.signal_id();
        EXPECT_EQ(value.value().int64_value(), 0) << value.signal_id();
    }
    EXPECT_FALSE(session.last_op_failed(0x09));
    EXPECT_FALSE(session.recovery_pending(0x09));

    script_setpoints_reply(1, 2, 3, 4);
    const auto again = read_signals(session, device, targets);
    ASSERT_TRUE(again.ok);
    EXPECT_EQ(again.values.at(0).value().int64_value(), 1);
    const int cached = setpoint_queries();
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), cached) << "cached";

    // Any failed I/O on the address since the reply (a reboot resets the
    // setpoints) reads them afresh, with the state unchanged.
    const auto state = transport.read_replies.at(DCMT_OP_GET_STATE);
    transport.read_replies.erase(DCMT_OP_GET_STATE);
    EXPECT_FALSE(read_signals(session, device, targets).ok);
    transport.read_replies[DCMT_OP_GET_STATE] = state;
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), cached + 1);

    // runtime::reset() empties the cache.
    n = setpoint_queries();
    runtime::reset();
    ASSERT_TRUE(read_signals(session, device, targets).ok);
    EXPECT_EQ(setpoint_queries(), n + 1);

    // A reply that is not this device's GET_SETPOINTS is a rejection.
    for (const auto &[why, bad] : std::initializer_list<std::pair<const char *, crumbs::RawFrame>>{
             {"another opcode", crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_STATE, make_setpoints_payload(1, 2, 3, 4)}},
             {"another type",
              crumbs::RawFrame{RLHT_TYPE_ID, DCMT_OP_GET_SETPOINTS, make_setpoints_payload(1, 2, 3, 4)}},
             {"too short", crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_SETPOINTS, {0x01, 0x02}}}}) {
        SCOPED_TRACE(why);
        forget_setpoints();
        transport.read_replies[DCMT_OP_GET_SETPOINTS] = bad;
        const uint64_t rejected = session.stats_for(0x09).rejected;
        const auto wrong = read_signals(session, device, targets);
        ASSERT_TRUE(wrong.ok);
        EXPECT_EQ(wrong.values.at(0).quality(), SignalValue::QUALITY_UNKNOWN);
        EXPECT_EQ(session.stats_for(0x09).rejected, rejected + 1);
    }
}

TEST_F(DcmtAdapterTest, ReadSignals_ClosedSpeed_ModeStringCorrect) {
    script_state_reply(make_closed_speed_payload(500, 500, 498, 501, 0x00, 0x00));

    const auto result = read_signals(session, device, {"mode"});

    ASSERT_TRUE(result.ok);
    EXPECT_EQ(result.values.at(0).value().string_value(), "closed_speed");
}

TEST_F(DcmtAdapterTest, ReadSignals_ClosedSpeed_TachFeedbackIsIndependent) {
    script_state_reply(make_closed_speed_payload(500, -500, 498, -501, 0x00, 0x00));
    script_setpoints_reply(7, 7, 500, -500);

    const auto result =
        read_signals(session, device, {"mode", "motor1_target", "motor1_value", "motor2_target", "motor2_value"});

    ASSERT_TRUE(result.ok);

    const auto find = [&](const std::string &id) -> const anolis::deviceprovider::v1::SignalValue * {
        for (const auto &sv : result.values) {
            if (sv.signal_id() == id) return &sv;
        }
        return nullptr;
    };

    EXPECT_EQ(find("mode")->value().string_value(), "closed_speed");
    EXPECT_EQ(find("motor1_target")->value().int64_value(), 500);
    EXPECT_EQ(find("motor1_value")->value().int64_value(), 498);
    EXPECT_EQ(find("motor2_target")->value().int64_value(), -500);
    EXPECT_EQ(find("motor2_value")->value().int64_value(), -501);
}

TEST_F(DcmtAdapterTest, ReadSignals_SubsetRequest_ReturnsOnlyRequested) {
    script_state_reply(make_open_loop_payload(100, 200, 0x00, 0x00));

    const auto result = read_signals(session, device, {"motor1_target", "mode"});

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.values.size(), 2u);
}

TEST_F(DcmtAdapterTest, ReadSignals_Estop_DecodedCorrectly) {
    script_state_reply(make_open_loop_payload(0, 0, 0x03, 0x01));  // both brakes + estop

    // estop is not in the curated default set, so request it (with the brakes)
    // explicitly.
    const auto result = read_signals(session, device, {"estop", "motor1_brake", "motor2_brake"});
    ASSERT_TRUE(result.ok);

    for (const auto &sv : result.values) {
        if (sv.signal_id() == "estop") {
            EXPECT_TRUE(sv.value().bool_value());
        } else if (sv.signal_id() == "motor1_brake") {
            EXPECT_TRUE(sv.value().bool_value());
        } else if (sv.signal_id() == "motor2_brake") {
            EXPECT_TRUE(sv.value().bool_value());
        }
    }
}

TEST_F(DcmtAdapterTest, ReadSignals_DefaultSet_IsCuratedSubset) {
    // [§7.2] empty signal_ids returns the curated default: measured motor values
    // + brake states (no mode/targets/estop).
    script_state_reply(make_open_loop_payload(200, -150, 0x01, 0x00));

    const auto result = read_signals(session, device, {});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 4u);
    EXPECT_EQ(result.values.at(0).signal_id(), "motor1_value");
    EXPECT_EQ(result.values.at(1).signal_id(), "motor2_value");
    EXPECT_EQ(result.values.at(2).signal_id(), "motor1_brake");
    EXPECT_EQ(result.values.at(3).signal_id(), "motor2_brake");
}

// #217: GET_INPUTS's raw counts, one query when any input signal is asked
// for on firmware advertising DCMT_CAP_INPUTS. A pin without its valid bit
// reads 0 with QUALITY_UNKNOWN whatever the reply carries, and so does every
// asked-for input signal when the query fails or the reply is not GET_INPUTS.
TEST_F(DcmtAdapterTest, ReadSignals_Inputs_RawCountsAndValidity) {
    using anolis::deviceprovider::v1::SignalValue;
    script_state_reply(make_open_loop_payload(0, 0, 0x00, 0x00));
    std::vector<uint8_t> inputs;
    append_u8(inputs, DCMT_INPUT_VALID_P1A | DCMT_INPUT_VALID_P1B | DCMT_INPUT_VALID_P2B);
    append_u8(inputs, 10);
    append_u16_le(inputs, 731);   // p1a
    append_u16_le(inputs, 1023);  // p1b
    append_u16_le(inputs, 77);    // p2a: not valid, so not reported
    append_u16_le(inputs, 512);   // p2b
    const crumbs::RawFrame reply{DCMT_TYPE_ID, DCMT_OP_GET_INPUTS, inputs};
    transport.read_replies[DCMT_OP_GET_INPUTS] = reply;
    const auto input_queries = [&] {
        int n = 0;
        for (const auto &[address, frame] : transport.sent_frames) {
            n += frame.opcode == crumbs::kSetReplyOpcode && !frame.payload.empty() &&
                 frame.payload[0] == DCMT_OP_GET_INPUTS;
        }
        return n;
    };
    const std::vector<std::string> asked = {"input_p1a", "input_p1b", "input_p2a", "input_p2b", "input_adc_bits"};

    EXPECT_TRUE(read_signals(session, device, asked).values.empty());  // not advertised
    EXPECT_EQ(input_queries(), 0);

    device.capability_profile.flags = DCMT_CAP_INPUTS;
    ASSERT_TRUE(read_signals(session, device, {"motor1_value"}).ok);
    EXPECT_EQ(input_queries(), 0) << "no input signal asked for";

    const auto result = read_signals(session, device, asked);
    ASSERT_TRUE(result.ok) << result.error_message;
    EXPECT_EQ(input_queries(), 1);
    ASSERT_EQ(result.values.size(), 5u);
    const struct {
        const char *id;
        uint64_t value;
        SignalValue::Quality quality;
    } expected[] = {{"input_p1a", 731u, SignalValue::QUALITY_OK},
                    {"input_p1b", 1023u, SignalValue::QUALITY_OK},
                    {"input_p2a", 0u, SignalValue::QUALITY_UNKNOWN},
                    {"input_p2b", 512u, SignalValue::QUALITY_OK},
                    {"input_adc_bits", 10u, SignalValue::QUALITY_OK}};
    for (std::size_t i = 0; i < 5; ++i) {
        SCOPED_TRACE(expected[i].id);
        EXPECT_EQ(result.values.at(i).signal_id(), expected[i].id);
        EXPECT_EQ(result.values.at(i).value().uint64_value(), expected[i].value);
        EXPECT_EQ(result.values.at(i).quality(), expected[i].quality);
    }

    // One pin alone is enough to query.
    const auto alone = read_signals(session, device, {"input_p1b"});
    ASSERT_EQ(alone.values.size(), 1u);
    EXPECT_EQ(alone.values.at(0).value().uint64_value(), 1023u);
    EXPECT_EQ(input_queries(), 2);

    // The other pattern: p1b and p2a valid, p1a and p2b not, each pin's own
    // count, so no pin reads another's bit or count.
    std::vector<uint8_t> flipped;
    append_u8(flipped, DCMT_INPUT_VALID_P1B | DCMT_INPUT_VALID_P2A);
    append_u8(flipped, 10);
    append_u16_le(flipped, 11);   // p1a: not valid
    append_u16_le(flipped, 222);  // p1b
    append_u16_le(flipped, 333);  // p2a
    append_u16_le(flipped, 44);   // p2b: not valid
    transport.read_replies[DCMT_OP_GET_INPUTS] = crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_INPUTS, flipped};
    const auto other = read_signals(session, device, asked);
    ASSERT_EQ(other.values.size(), 5u);
    const struct {
        uint64_t value;
        SignalValue::Quality quality;
    } flipped_expected[] = {{0u, SignalValue::QUALITY_UNKNOWN},
                            {222u, SignalValue::QUALITY_OK},
                            {333u, SignalValue::QUALITY_OK},
                            {0u, SignalValue::QUALITY_UNKNOWN},
                            {10u, SignalValue::QUALITY_OK}};
    for (std::size_t i = 0; i < 5; ++i) {
        SCOPED_TRACE(other.values.at(i).signal_id());
        EXPECT_EQ(other.values.at(i).value().uint64_value(), flipped_expected[i].value);
        EXPECT_EQ(other.values.at(i).quality(), flipped_expected[i].quality);
    }

    for (const auto &[why, bad] : std::initializer_list<std::pair<const char *, crumbs::RawFrame>>{
             {"another opcode", crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_STATE, inputs}},
             {"another type", crumbs::RawFrame{RLHT_TYPE_ID, DCMT_OP_GET_INPUTS, inputs}},
             {"too short", crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_INPUTS, {0x0F, 10}}}}) {
        SCOPED_TRACE(why);
        transport.read_replies[DCMT_OP_GET_INPUTS] = bad;
        const uint64_t rejected_before = session.stats_for(0x09).rejected;
        const auto unread = read_signals(session, device, asked);
        ASSERT_TRUE(unread.ok) << unread.error_message;
        ASSERT_EQ(unread.values.size(), 5u);
        for (const auto &value : unread.values) {
            EXPECT_EQ(value.quality(), SignalValue::QUALITY_UNKNOWN) << value.signal_id();
            EXPECT_EQ(value.value().uint64_value(), 0u) << value.signal_id();
        }
        EXPECT_EQ(session.stats_for(0x09).rejected, rejected_before + 1) << "a bad reply is a rejection";
    }
    transport.read_replies.erase(DCMT_OP_GET_INPUTS);
    const auto failed = read_signals(session, device, asked);
    ASSERT_TRUE(failed.ok) << failed.error_message;
    ASSERT_EQ(failed.values.size(), 5u);
    for (const auto &value : failed.values) {
        EXPECT_EQ(value.quality(), SignalValue::QUALITY_UNKNOWN) << value.signal_id();
    }
    // #265: a side query, so its failure arms no recovery with the next good
    // read, which would re-drive the safe outputs mid-run.
    EXPECT_FALSE(session.last_op_failed(0x09));
    ASSERT_TRUE(read_signals(session, device, {"motor1_value"}).ok);
    EXPECT_FALSE(session.recovery_pending(0x09));
}

// #217: the faults signal comes from GET_FAULTS, queried only when asked for
// on firmware advertising DCMT_CAP_FAULTS; a failed query reports it with
// QUALITY_UNKNOWN and leaves the state signals as read.
TEST_F(DcmtAdapterTest, ReadSignals_Faults_QueriedOnlyWhenAskedAndAdvertised) {
    script_state_reply(make_open_loop_payload(0, 0, 0x00, 0x00));
    transport.read_replies[BREAD_OP_GET_FAULTS] =
        crumbs::RawFrame{DCMT_TYPE_ID, BREAD_OP_GET_FAULTS, {DCMT_FAULT_M2_STALL}};
    const auto queried = [&] { return sent_with_opcode(transport, crumbs::kSetReplyOpcode) != nullptr; };
    const auto fault_queries = [&] {
        int n = 0;
        for (const auto &[address, frame] : transport.sent_frames) {
            n += frame.opcode == crumbs::kSetReplyOpcode && !frame.payload.empty() &&
                 frame.payload[0] == BREAD_OP_GET_FAULTS;
        }
        return n;
    };
    ASSERT_FALSE(queried());

    // Not advertised: not offered, not queried.
    EXPECT_TRUE(read_signals(session, device, {"faults"}).values.empty());
    EXPECT_EQ(fault_queries(), 0);

    device.capability_profile.flags = DCMT_CAP_FAULTS;
    // The default set leaves it out.
    ASSERT_TRUE(read_signals(session, device, {}).ok);
    EXPECT_EQ(fault_queries(), 0);

    const auto asked = read_signals(session, device, {"motor1_value", "faults"});
    ASSERT_TRUE(asked.ok) << asked.error_message;
    ASSERT_EQ(asked.values.size(), 2u);
    EXPECT_EQ(asked.values.at(1).signal_id(), "faults");
    EXPECT_EQ(asked.values.at(1).value().uint64_value(), DCMT_FAULT_M2_STALL);
    EXPECT_EQ(asked.values.at(1).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_EQ(fault_queries(), 1);

    transport.read_replies.erase(BREAD_OP_GET_FAULTS);
    const auto failed = read_signals(session, device, {"motor1_value", "faults"});
    ASSERT_TRUE(failed.ok) << failed.error_message;
    ASSERT_EQ(failed.values.size(), 2u);
    EXPECT_EQ(failed.values.at(0).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_EQ(failed.values.at(1).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_UNKNOWN);
}

TEST_F(DcmtAdapterTest, BuildFrame_ClearFaults_SendsAnEmptyClear) {
    crumbs::RawFrame frame;
    ASSERT_TRUE(build_frame(8, {}, frame).ok);
    EXPECT_EQ(frame.opcode, BREAD_OP_CLEAR_FAULTS);
    EXPECT_TRUE(frame.payload.empty());
}

// #217: each encoder count in every mode, open loop included, so a jam
// (position not moving under PWM) can be seen. Motor N's only where the
// firmware advertises DCMT_CAP_ENCODER_MN and the device has encoders; the
// count is the full i32, wrapping.
TEST_F(DcmtAdapterTest, ReadSignals_EncoderPositions_PerMotorEncoderBit) {
    script_state_reply(make_state_payload(DCMT_MODE_OPEN_LOOP, 120, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 100000,
                                          INT32_MIN + 5, BREAD_INVALID_I16, BREAD_INVALID_I16, 0x00, 0x00));
    const std::vector<std::string> ids = {"motor1_position", "motor2_position"};
    const auto ids_of = [](const AdapterReadResult &r) {
        std::vector<std::string> out;
        for (const auto &v : r.values) out.push_back(v.signal_id());
        return out;
    };
    EXPECT_TRUE(read_signals(session, device, ids).values.empty()) << "no encoder bit";

    // dcmt0's port-2-only build: motor 2 only.
    device.capability_profile.flags = DCMT_CAP_ENCODER_M2;
    const auto m2 = read_signals(session, device, ids);
    ASSERT_TRUE(m2.ok) << m2.error_message;
    ASSERT_EQ(ids_of(m2), std::vector<std::string>{"motor2_position"});
    EXPECT_EQ(m2.values.at(0).value().int64_value(), int64_t{INT32_MIN} + 5);

    device.capability_profile.flags = DCMT_CAP_ENCODER_M1;
    const auto m1 = read_signals(session, device, ids);
    ASSERT_EQ(ids_of(m1), std::vector<std::string>{"motor1_position"});
    EXPECT_EQ(m1.values.at(0).value().int64_value(), 100000);

    device.capability_profile.flags = DCMT_CAP_ENCODER_M1 | DCMT_CAP_ENCODER_M2;
    EXPECT_EQ(ids_of(read_signals(session, device, ids)), ids);
    EXPECT_EQ(read_signals(session, device, {}).values.size(), 4u) << "not in the default set";

    device.encoders = false;
    EXPECT_TRUE(read_signals(session, device, ids).values.empty()) << "encoders: false";
}

TEST_F(DcmtAdapterTest, ReadSignals_TruncatedPayload_ReturnsInternal) {
    // Only 4 bytes, too short for the fixed 19-byte payload.
    transport.read_replies[DCMT_OP_GET_STATE] =
        crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_STATE, {0x00, 0x10, 0x00, 0x10}};

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

TEST_F(DcmtAdapterTest, ReadSignals_ModuleMajorFourNineteenBytePayload_ReturnsInternal) {
    // Module major 4 firmware sent 19 bytes; the parser takes exactly 20.
    std::vector<uint8_t> payload = make_open_loop_payload(10, 20, 0x00, 0x00);
    payload.pop_back();
    ASSERT_EQ(payload.size(), 19u);
    script_state_reply(payload);

    const auto result = read_signals(session, device, {"motor1_value"});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

TEST_F(DcmtAdapterTest, ReadSignals_EstopCount_DecodedFromNineteenBytePayload) {
    script_state_reply(make_state_payload(DCMT_MODE_OPEN_LOOP, 0, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          BREAD_INVALID_I16, BREAD_INVALID_I16, 0x00, 0x00, 7));

    const auto result = read_signals(session, device, {"estop_count"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 1u);
    EXPECT_EQ(result.values.at(0).signal_id(), "estop_count");
    EXPECT_EQ(result.values.at(0).value().uint64_value(), 7u);
}

TEST_F(DcmtAdapterTest, ReadSignals_InvalidClosedSpeedSentinel_ReturnsInternal) {
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, 0, 100, 100, 0, 0, BREAD_INVALID_I16,
                                          BREAD_INVALID_I16, 0x00, 0x00));

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

TEST_F(DcmtAdapterTest, ReadSignals_WrongTypeId_ReturnsInternal) {
    transport.read_replies[DCMT_OP_GET_STATE] =
        crumbs::RawFrame{0x99u, DCMT_OP_GET_STATE, make_open_loop_payload(0, 0, 0, 0)};

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

// A rejected reply must show in the address stats. The session counted the
// I/O as ok -- a frame came back -- so without `rejected` the health surface
// reports a clean device while the runtime sees the read fail
// (anolis-provider-bread#129).
TEST_F(DcmtAdapterTest, ReadSignals_RejectedHeader_IsCountedBesideIoOk) {
    // The reply is keyed by the opcode the adapter asked for, but carries a
    // different one -- a valid frame that is not the answer to this request.
    transport.read_replies[DCMT_OP_GET_STATE] =
        crumbs::RawFrame{DCMT_TYPE_ID, 0x7Fu, make_open_loop_payload(0, 0, 0, 0)};

    const auto result = read_signals(session, device, {});
    ASSERT_FALSE(result.ok);

    const auto stats = session.stats_for(static_cast<uint8_t>(device.address));
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.failed, 0U);
    EXPECT_EQ(stats.rejected, 1U);
}

TEST_F(DcmtAdapterTest, ReadSignals_MalformedPayload_IsCountedAsRejected) {
    transport.read_replies[DCMT_OP_GET_STATE] =
        crumbs::RawFrame{DCMT_TYPE_ID, DCMT_OP_GET_STATE, {0x00, 0x10, 0x00, 0x10}};

    const auto result = read_signals(session, device, {});
    ASSERT_FALSE(result.ok);

    EXPECT_EQ(session.stats_for(static_cast<uint8_t>(device.address)).rejected, 1U);
}

TEST_F(DcmtAdapterTest, ReadSignals_CleanRead_IsNotRejected) {
    script_state_reply(make_open_loop_payload(100, -50, 0x00, 0x00));

    const auto result = read_signals(session, device, {});
    ASSERT_TRUE(result.ok);

    const auto stats = session.stats_for(static_cast<uint8_t>(device.address));
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.rejected, 0U);
}

TEST_F(DcmtAdapterTest, ReadSignals_SessionFails_ReturnsUnavailable) {
    transport.read_error = crumbs::SessionErrorCode::ReadFailed;

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_UNAVAILABLE);
}

TEST_F(DcmtAdapterTest, ReadSignals_SessionTimesOut_ReturnsDeadlineExceeded) {
    transport.read_error = crumbs::SessionErrorCode::Timeout;

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_DEADLINE_EXCEEDED);
}

// ---------------------------------------------------------------------------
// call tests
// ---------------------------------------------------------------------------

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_SendsCorrectPayload) {
    const auto args = make_args({
        {"motor1_pwm", make_int64_val(200)},
        {"motor2_pwm", make_int64_val(-150)},
    });

    const auto result = call(session, device, 1u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    const crumbs::RawFrame *sent = sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP);
    ASSERT_NE(sent, nullptr);
    const auto &f = *sent;
    EXPECT_EQ(f.type_id, static_cast<uint8_t>(DCMT_TYPE_ID));
    EXPECT_EQ(f.opcode, static_cast<uint8_t>(DCMT_OP_SET_OPEN_LOOP));
    ASSERT_EQ(f.payload.size(), 4u);

    int16_t m1 = 0, m2 = 0;
    read_i16_le(f.payload, 0u, m1);
    read_i16_le(f.payload, 2u, m2);
    EXPECT_EQ(m1, 200);
    EXPECT_EQ(m2, -150);
}

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_PwmOverRange_ReturnsOutOfRange) {
    const auto args = make_args({
        {"motor1_pwm", make_int64_val(256)},  // above Nano PWM ceiling
        {"motor2_pwm", make_int64_val(0)},
    });

    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_EQ(result.error_message, "motor PWM values must be in [-255, 255]");
    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST_F(DcmtAdapterTest, Call_SetBrake_SendsCorrectPayload) {
    const auto args = make_args({
        {"motor1_brake", make_bool_val(true)},
        {"motor2_brake", make_bool_val(false)},
    });

    const auto result = call(session, device, 2u, args);

    ASSERT_TRUE(result.ok);
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 2u);
    EXPECT_EQ(payload.at(0), 1u);
    EXPECT_EQ(payload.at(1), 0u);
}

// Module major 5: SET_MODE carries [mode1][mode2]. set_mode (3) sends one
// mode for both motors; set_motor_modes (9) sends each motor's.
TEST_F(DcmtAdapterTest, Call_SetModeAndSetMotorModes_SendBothMotorsModes) {
    ASSERT_TRUE(call(session, device, 3u, make_args({{"mode", make_string_val("open_loop")}})).ok);
    EXPECT_EQ(transport.sent_frames.at(0).second.payload,
              (std::vector<uint8_t>{DCMT_MODE_OPEN_LOOP, DCMT_MODE_OPEN_LOOP}));
    EXPECT_EQ(transport.sent_frames.at(0).second.payload.size(), DCMT_SET_MODE_PAYLOAD_LEN);

    transport.sent_frames.clear();
    ASSERT_TRUE(call(session, device, 3u, make_args({{"mode", make_string_val("closed_speed")}})).ok);
    EXPECT_EQ(transport.sent_frames.at(0).second.payload,
              (std::vector<uint8_t>{DCMT_MODE_CLOSED_SPEED, DCMT_MODE_CLOSED_SPEED}));

    transport.sent_frames.clear();
    ASSERT_TRUE(call(session, device, 9u,
                     make_args({{"motor1_mode", make_string_val("closed_speed")},
                                {"motor2_mode", make_string_val("open_loop")}}))
                    .ok);
    EXPECT_EQ(transport.sent_frames.at(0).second.payload,
              (std::vector<uint8_t>{DCMT_MODE_CLOSED_SPEED, DCMT_MODE_OPEN_LOOP}));
    EXPECT_EQ(transport.sent_frames.at(0).second.opcode, DCMT_OP_SET_MODE);

    transport.sent_frames.clear();
    ASSERT_TRUE(call(session, device, 9u,
                     make_args({{"motor1_mode", make_string_val("open_loop")},
                                {"motor2_mode", make_string_val("closed_position")}}))
                    .ok);
    EXPECT_EQ(transport.sent_frames.at(0).second.payload,
              (std::vector<uint8_t>{DCMT_MODE_OPEN_LOOP, DCMT_MODE_CLOSED_POSITION}));

    for (const auto &[why, id, args] : std::initializer_list<std::tuple<const char *, uint32_t, ValueMap>>{
             {"set_mode without mode", 3u, make_args({})},
             {"set_mode unknown mode", 3u, make_args({{"mode", make_string_val("warp")}})},
             {"motor 1 alone", 9u, make_args({{"motor1_mode", make_string_val("open_loop")}})},
             {"motor 2 alone", 9u, make_args({{"motor2_mode", make_string_val("open_loop")}})},
             {"unknown motor mode", 9u,
              make_args({{"motor1_mode", make_string_val("open_loop")}, {"motor2_mode", make_string_val("warp")}})}}) {
        SCOPED_TRACE(why);
        transport.sent_frames.clear();
        const auto refused = call(session, device, id, args);
        EXPECT_FALSE(refused.ok);
        EXPECT_EQ(refused.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
        EXPECT_TRUE(transport.sent_frames.empty());
    }
}

// Each motor's value and target follow its own mode: the impeller on closed
// speed beside a pump in open loop. `mode` reads "mixed" while they differ.
TEST_F(DcmtAdapterTest, ReadSignals_MixedModes_EachMotorByItsOwnMode) {
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, -90, BREAD_INVALID_I16, BREAD_INVALID_I16, 5000, 0,
                                          118, BREAD_INVALID_I16, 0x00, 0x00, 0, DCMT_MODE_OPEN_LOOP));
    script_setpoints_reply(7, 8, 120, 9);
    const auto result = read_signals(
        session, device,
        {"mode", "motor1_mode", "motor2_mode", "motor1_value", "motor2_value", "motor1_target", "motor2_target"});
    ASSERT_TRUE(result.ok) << result.error_message;
    std::map<std::string, anolis::deviceprovider::v1::Value> got;
    for (const auto &v : result.values) got[v.signal_id()] = v.value();
    EXPECT_EQ(got.at("mode").string_value(), "mixed");
    EXPECT_EQ(got.at("motor1_mode").string_value(), "closed_speed");
    EXPECT_EQ(got.at("motor2_mode").string_value(), "open_loop");
    EXPECT_EQ(got.at("motor1_value").int64_value(), 118) << "speed";
    EXPECT_EQ(got.at("motor2_value").int64_value(), -90) << "PWM";
    EXPECT_EQ(got.at("motor1_target").int64_value(), 120) << "the speed setpoint";
    EXPECT_EQ(got.at("motor2_target").int64_value(), -90) << "the PWM, not a setpoint";

    // An invalid speed on the closed-speed motor is a malformed reply; the
    // open-loop motor's speed field is not looked at.
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          BREAD_INVALID_I16, 5, 0x00, 0x00, 0, DCMT_MODE_OPEN_LOOP));
    EXPECT_FALSE(read_signals(session, device, {"motor2_value"}).ok);
    script_state_reply(make_state_payload(DCMT_MODE_OPEN_LOOP, 0, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          BREAD_INVALID_I16, 33, 0x00, 0x00, 0, DCMT_MODE_CLOSED_SPEED));
    const auto m2 = read_signals(session, device, {"motor2_value"});
    ASSERT_TRUE(m2.ok) << m2.error_message;
    EXPECT_EQ(m2.values.at(0).value().int64_value(), 33);

    // The other way round: motor 2 in closed speed, motor 1 open loop.
    forget_setpoints();
    script_state_reply(make_state_payload(DCMT_MODE_OPEN_LOOP, 70, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          BREAD_INVALID_I16, 95, 0x00, 0x00, 0, DCMT_MODE_CLOSED_SPEED));
    script_setpoints_reply(0, 0, 11, 100);
    const auto m2closed = read_signals(session, device, {"motor1_target", "motor2_target", "motor2_value"});
    ASSERT_TRUE(m2closed.ok) << m2closed.error_message;
    std::map<std::string, anolis::deviceprovider::v1::SignalValue> by_id;
    for (const auto &v : m2closed.values) by_id[v.signal_id()] = v;
    EXPECT_EQ(by_id.at("motor1_target").value().int64_value(), 70) << "motor 1's PWM";
    EXPECT_EQ(by_id.at("motor2_target").value().int64_value(), 100) << "motor 2's speed setpoint";
    EXPECT_EQ(by_id.at("motor2_target").quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_EQ(by_id.at("motor2_value").value().int64_value(), 95);

    // A mode byte that is no mode, on either motor, is a malformed reply.
    for (const auto &[bad1, bad2] :
         std::initializer_list<std::pair<uint8_t, int>>{{0x7F, DCMT_MODE_OPEN_LOOP}, {DCMT_MODE_OPEN_LOOP, 0x7F}}) {
        script_state_reply(make_state_payload(bad1, 0, 0, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0, BREAD_INVALID_I16,
                                              BREAD_INVALID_I16, 0x00, 0x00, 0, bad2));
        EXPECT_FALSE(read_signals(session, device, {"mode"}).ok) << int(bad1) << "/" << bad2;
    }

    // A pump-only read in mixed modes sends no GET_SETPOINTS.
    forget_setpoints();
    transport.read_replies.erase(DCMT_OP_GET_SETPOINTS);
    script_state_reply(make_state_payload(DCMT_MODE_CLOSED_SPEED, 0, -90, BREAD_INVALID_I16, BREAD_INVALID_I16, 0, 0,
                                          118, BREAD_INVALID_I16, 0x00, 0x00, 0, DCMT_MODE_OPEN_LOOP));
    const auto pump = read_signals(session, device, {"motor2_target"});
    ASSERT_TRUE(pump.ok);
    EXPECT_EQ(pump.values.at(0).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_EQ(pump.values.at(0).value().int64_value(), -90);
}

// encoders: false (#179): a direct call cannot enter a closed loop either.
TEST_F(DcmtAdapterTest, Call_SetMode_ClosedModeRefusedWithoutEncoders) {
    device.encoders = false;

    for (const char *mode : {"closed_position", "closed_speed"}) {
        const auto result = call(session, device, 3u, make_args({{"mode", make_string_val(mode)}}));
        EXPECT_FALSE(result.ok) << mode;
        EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT) << mode;
    }
    // Per motor too: motor 2 alone in a closed loop is refused.
    const auto motor2 = call(
        session, device, 9u,
        make_args({{"motor1_mode", make_string_val("open_loop")}, {"motor2_mode", make_string_val("closed_speed")}}));
    EXPECT_FALSE(motor2.ok);
    EXPECT_TRUE(transport.sent_frames.empty());

    ASSERT_TRUE(call(session, device, 3u, make_args({{"mode", make_string_val("open_loop")}})).ok);
}

TEST_F(DcmtAdapterTest, Call_SetMode_InvalidMode_ReturnsInvalidArgument) {
    const auto args = make_args({{"mode", make_string_val("warp")}});

    const auto result = call(session, device, 3u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
}

// The contracts' own SET_SETPOINT helper, run through a capturing write_fn,
// gives the reference payload the provider's frame must match byte for byte.
std::vector<uint8_t> contracts_set_setpoint_payload(uint8_t loop, int32_t target1, int32_t target2) {
    struct Capture {
        std::vector<uint8_t> bytes;
    } capture;
    crumbs_context_t ctx{};
    crumbs_init(&ctx, CRUMBS_ROLE_CONTROLLER, 0);
    crumbs_device_t dev{};
    dev.ctx = &ctx;
    dev.addr = 0x09;
    dev.io = &capture;
    dev.write_fn = [](void *user, uint8_t, const uint8_t *data, size_t len) -> int {
        static_cast<Capture *>(user)->bytes.assign(data, data + len);
        return 0;
    };
    EXPECT_EQ(dcmt_send_set_setpoint(&dev, loop, target1, target2), 0);

    crumbs_message_t msg{};
    EXPECT_EQ(crumbs_decode_message(capture.bytes.data(), capture.bytes.size(), &msg, nullptr), 0);
    EXPECT_EQ(msg.opcode, DCMT_OP_SET_SETPOINT);
    return {msg.data, msg.data + msg.data_len};
}

// Module major 4: one 9-byte SET_SETPOINT, [loop][target1:i32][target2:i32],
// as the contracts encode it. Targets past int16 now fit.
TEST_F(DcmtAdapterTest, Call_SetSetpoint_SendsTheNineByteForm) {
    for (const auto &[name, byte, t1, t2] : std::initializer_list<std::tuple<std::string, uint8_t, int32_t, int32_t>>{
             {"position", DCMT_PID_LOOP_POSITION, 100000, -500}, {"speed", DCMT_PID_LOOP_SPEED, 300, -40}}) {
        SCOPED_TRACE(name);
        transport.sent_frames.clear();
        const auto result = call(session, device, 4u,
                                 make_args({{"loop", make_string_val(name)},
                                            {"motor1_target", make_int64_val(t1)},
                                            {"motor2_target", make_int64_val(t2)}}));
        ASSERT_TRUE(result.ok) << result.error_message;
        const crumbs::RawFrame *sent = sent_with_opcode(transport, DCMT_OP_SET_SETPOINT);
        ASSERT_NE(sent, nullptr);
        ASSERT_EQ(sent->payload.size(), DCMT_SET_SETPOINT_PAYLOAD_LEN);
        EXPECT_EQ(sent->payload, contracts_set_setpoint_payload(byte, t1, t2));
    }
}

// `loop` is required and must be a loop; each loop's targets are bounded by
// the contracts' maxima, which the firmware also enforces.
TEST_F(DcmtAdapterTest, BuildFrame_SetSetpoint_LoopRequiredAndTargetsBoundedPerLoop) {
    const auto build = [&](std::optional<std::string> loop, int64_t t1, int64_t t2) {
        ValueMap args = make_args({{"motor1_target", make_int64_val(t1)}, {"motor2_target", make_int64_val(t2)}});
        if (loop) args["loop"] = make_string_val(*loop);
        crumbs::RawFrame frame;
        return build_frame(4, args, frame);
    };
    EXPECT_EQ(build(std::nullopt, 0, 0).error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
    EXPECT_EQ(build("torque", 0, 0).error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);

    EXPECT_TRUE(build("position", DCMT_POSITION_TARGET_MAX, -DCMT_POSITION_TARGET_MAX).ok);
    EXPECT_EQ(build("position", int64_t{DCMT_POSITION_TARGET_MAX} + 1, 0).error_code,
              anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_EQ(build("position", 0, -int64_t{DCMT_POSITION_TARGET_MAX} - 1).error_code,
              anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);

    EXPECT_TRUE(build("speed", DCMT_SPEED_TARGET_MAX, -DCMT_SPEED_TARGET_MAX).ok);
    EXPECT_EQ(build("speed", int64_t{DCMT_SPEED_TARGET_MAX} + 1, 0).error_code,
              anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_EQ(build("speed", 0, -int64_t{DCMT_SPEED_TARGET_MAX} - 1).error_code,
              anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
}

// SET_SPEED_FF (function 10): the six fields as the contracts' own
// dcmt_send_set_speed_ff encodes them, byte for byte; values past a field's
// width are refused before anything is sent.
TEST_F(DcmtAdapterTest, Call_SetSpeedFf_SendsTheContractsPayload) {
    struct Capture {
        std::vector<uint8_t> bytes;
    } capture;
    crumbs_context_t ctx{};
    crumbs_init(&ctx, CRUMBS_ROLE_CONTROLLER, 0);
    crumbs_device_t dev{};
    dev.ctx = &ctx;
    dev.addr = 0x09;
    dev.io = &capture;
    dev.write_fn = [](void *user, uint8_t, const uint8_t *data, size_t len) -> int {
        static_cast<Capture *>(user)->bytes.assign(data, data + len);
        return 0;
    };
    ASSERT_EQ(dcmt_send_set_speed_ff(&dev, 0, 1494, 20, 7, 65535, 255), 0);
    crumbs_message_t expected{};
    ASSERT_EQ(crumbs_decode_message(capture.bytes.data(), capture.bytes.size(), &expected, nullptr), 0);

    const auto args = [](uint64_t static1, uint64_t slope1, uint64_t trim1, uint64_t static2, uint64_t slope2,
                         uint64_t trim2) {
        return make_args({{"static1", make_uint64_val(static1)},
                          {"rpm_per_pwm1_x1000", make_uint64_val(slope1)},
                          {"trim1", make_uint64_val(trim1)},
                          {"static2", make_uint64_val(static2)},
                          {"rpm_per_pwm2_x1000", make_uint64_val(slope2)},
                          {"trim2", make_uint64_val(trim2)}});
    };
    const auto result = call(session, device, 10u, args(0, 1494, 20, 7, 65535, 255));
    ASSERT_TRUE(result.ok) << result.error_message;
    const crumbs::RawFrame *sent = sent_with_opcode(transport, DCMT_OP_SET_SPEED_FF);
    ASSERT_NE(sent, nullptr);
    ASSERT_EQ(sent->payload.size(), DCMT_SET_SPEED_FF_PAYLOAD_LEN);
    EXPECT_EQ(sent->payload, std::vector<uint8_t>(expected.data, expected.data + expected.data_len));

    transport.sent_frames.clear();
    for (const auto &bad : {args(256, 0, 0, 0, 0, 0), args(0, 65536, 0, 0, 0, 0), args(0, 0, 256, 0, 0, 0),
                            args(0, 0, 0, 256, 0, 0), args(0, 0, 0, 0, 65536, 0), args(0, 0, 0, 0, 0, 256)}) {
        const auto refused = call(session, device, 10u, bad);
        EXPECT_FALSE(refused.ok);
        EXPECT_EQ(refused.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    }
    ValueMap missing = args(0, 0, 0, 0, 0, 0);
    missing.erase("trim2");
    EXPECT_EQ(call(session, device, 10u, missing).error_code,
              anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
    EXPECT_EQ(sent_with_opcode(transport, DCMT_OP_SET_SPEED_FF), nullptr);
}

// The contracts' own SET_PID helper, run through a capturing write_fn, gives
// the reference payload the provider's frame must match byte for byte.
std::vector<uint8_t> contracts_set_pid_payload(uint8_t loop, uint16_t kp1, uint16_t ki1, uint16_t kd1, uint16_t kp2,
                                               uint16_t ki2, uint16_t kd2) {
    struct Capture {
        std::vector<uint8_t> bytes;
    } capture;
    crumbs_context_t ctx{};
    crumbs_init(&ctx, CRUMBS_ROLE_CONTROLLER, 0);
    crumbs_device_t dev{};
    dev.ctx = &ctx;
    dev.addr = 0x09;
    dev.io = &capture;
    dev.write_fn = [](void *user, uint8_t, const uint8_t *data, size_t len) -> int {
        static_cast<Capture *>(user)->bytes.assign(data, data + len);
        return 0;
    };
    EXPECT_EQ(dcmt_send_set_pid(&dev, loop, kp1, ki1, kd1, kp2, ki2, kd2), 0);

    crumbs_message_t msg{};
    EXPECT_EQ(crumbs_decode_message(capture.bytes.data(), capture.bytes.size(), &msg, nullptr), 0);
    EXPECT_EQ(msg.type_id, DCMT_TYPE_ID);
    EXPECT_EQ(msg.opcode, DCMT_OP_SET_PID);
    return {msg.data, msg.data + msg.data_len};
}

ValueMap make_pid_x1000_args(uint64_t kp1, uint64_t ki1, uint64_t kd1, uint64_t kp2, uint64_t ki2, uint64_t kd2) {
    return DcmtAdapterTest::make_args({
        {"kp1_x1000", make_uint64_val(kp1)},
        {"ki1_x1000", make_uint64_val(ki1)},
        {"kd1_x1000", make_uint64_val(kd1)},
        {"kp2_x1000", make_uint64_val(kp2)},
        {"ki2_x1000", make_uint64_val(ki2)},
        {"kd2_x1000", make_uint64_val(kd2)},
    });
}

TEST_F(DcmtAdapterTest, Call_SetPidX1000_SendsPositionLoopU16X1000Payload) {
    // 0.15 / 0.01 / 0.01, the DCMT default gains, which x10 could not express.
    const auto result = call(session, device, 5u, make_pid_x1000_args(150u, 10u, 10u, 150u, 10u, 65535u));

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    const crumbs::RawFrame &frame = transport.sent_frames.at(0).second;
    EXPECT_EQ(frame.type_id, DCMT_TYPE_ID);
    EXPECT_EQ(frame.opcode, DCMT_OP_SET_PID);
    ASSERT_EQ(frame.payload.size(), static_cast<size_t>(DCMT_SET_PID_PAYLOAD_LEN));
    EXPECT_EQ(frame.payload, contracts_set_pid_payload(DCMT_PID_LOOP_POSITION, 150u, 10u, 10u, 150u, 10u, 65535u));

    // And the firmware-side parser reads it back as the same gains.
    dcmt_set_pid_t parsed{};
    ASSERT_EQ(dcmt_parse_set_pid_payload(frame.payload.data(), static_cast<uint8_t>(frame.payload.size()), &parsed), 0);
    EXPECT_EQ(parsed.loop, DCMT_PID_LOOP_POSITION);
    EXPECT_EQ(parsed.kp1_x1000, 150u);
    EXPECT_EQ(parsed.ki1_x1000, 10u);
    EXPECT_EQ(parsed.kd2_x1000, 65535u);
}

TEST_F(DcmtAdapterTest, Call_SetSpeedPidX1000_SendsSpeedLoopU16X1000Payload) {
    const auto result = call(session, device, 7u, make_pid_x1000_args(1u, 2u, 3u, 4u, 5u, 6u));

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    const crumbs::RawFrame &frame = transport.sent_frames.at(0).second;
    EXPECT_EQ(frame.opcode, DCMT_OP_SET_PID);
    EXPECT_EQ(frame.payload, contracts_set_pid_payload(DCMT_PID_LOOP_SPEED, 1u, 2u, 3u, 4u, 5u, 6u));
}

TEST_F(DcmtAdapterTest, Call_SetPidX1000_GainAbove65535_ReturnsOutOfRange) {
    for (const uint32_t function_id : {5u, 7u}) {
        const auto result = call(session, device, function_id, make_pid_x1000_args(0u, 0u, 0u, 0u, 0u, 65536u));

        EXPECT_FALSE(result.ok);
        EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    }
    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST_F(DcmtAdapterTest, Call_SetPidX1000_OldX10ArgNames_ReturnsInvalidArgument) {
    const auto args = make_args({
        {"kp1_x10", make_uint64_val(20u)},
        {"ki1_x10", make_uint64_val(10u)},
        {"kd1_x10", make_uint64_val(5u)},
        {"kp2_x10", make_uint64_val(18u)},
        {"ki2_x10", make_uint64_val(8u)},
        {"kd2_x10", make_uint64_val(4u)},
    });

    const auto result = call(session, device, 5u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST_F(DcmtAdapterTest, Call_UnknownFunctionId_ReturnsNotFound) {
    const auto result = call(session, device, 99u, make_args({}));

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_NOT_FOUND);
}

TEST_F(DcmtAdapterTest, Call_MissingRequiredArg_ReturnsInvalidArgument) {
    // set_open_loop: only motor1_pwm provided
    const auto args = make_args({{"motor1_pwm", make_int64_val(100)}});

    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
}

TEST_F(DcmtAdapterTest, Call_SendTimesOut_ReturnsDeadlineExceeded) {
    transport.send_error = crumbs::SessionErrorCode::Timeout;

    const auto args = make_args({{"motor1_pwm", make_int64_val(100)}, {"motor2_pwm", make_int64_val(-50)}});
    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_DEADLINE_EXCEEDED);
}

TEST_F(DcmtAdapterTest, Call_ClearWatchdogTrip_SendsEmptyClearFrame) {
    const auto result = call(session, device, 6u, make_args({}));

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    EXPECT_EQ(transport.sent_frames[0].first, 0x09u);
    const crumbs::RawFrame &frame = transport.sent_frames[0].second;
    EXPECT_EQ(frame.type_id, DCMT_TYPE_ID);
    EXPECT_EQ(frame.opcode, BREAD_OP_CLEAR_WATCHDOG_TRIP);
    EXPECT_EQ(frame.opcode, 0x7Cu);
    EXPECT_TRUE(frame.payload.empty());
}

// ---------------------------------------------------------------------------
// #202: a motor command to a motor whose brake is engaged is refused
// ---------------------------------------------------------------------------

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_RefusedWhileThatMotorsBrakeIsEngaged) {
    script_state_reply(make_open_loop_payload(0, 0, 0x02u, 0u));  // motor2 braked
    const auto result =
        call(session, device, 1u, make_args({{"motor1_pwm", make_int64_val(0)}, {"motor2_pwm", make_int64_val(120)}}));

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_FAILED_PRECONDITION);
    EXPECT_NE(result.error_message.find("motor2"), std::string::npos) << result.error_message;
    EXPECT_NE(result.error_message.find("set_brake"), std::string::npos) << result.error_message;
    EXPECT_EQ(sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP), nullptr);
}

TEST_F(DcmtAdapterTest, Call_SetSetpoint_RefusedWhileThatMotorsBrakeIsEngaged) {
    script_state_reply(make_closed_speed_payload(0, 0, 0, 0, 0x01u, 0u));  // motor1 braked
    const auto result = call(session, device, 4u,
                             make_args({{"loop", make_string_val("speed")},
                                        {"motor1_target", make_int64_val(500)},
                                        {"motor2_target", make_int64_val(0)}}));

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_FAILED_PRECONDITION);
    EXPECT_NE(result.error_message.find("motor1"), std::string::npos) << result.error_message;
    EXPECT_EQ(sent_with_opcode(transport, DCMT_OP_SET_SETPOINT), nullptr);
}

// The brake check reads the i32 targets after the loop byte. A zero speed
// setpoint goes out to a braked board, and a nonzero one is refused.
TEST_F(DcmtAdapterTest, Call_SetSetpointLoop_TheBrakeCheckReadsTheTargets) {
    script_state_reply(make_closed_speed_payload(0, 0, 0, 0, 0x01u, 0u));  // motor1 braked
    const auto zero = call(session, device, 4u,
                           make_args({{"motor1_target", make_int64_val(0)},
                                      {"motor2_target", make_int64_val(0)},
                                      {"loop", make_string_val("speed")}}));
    EXPECT_TRUE(zero.ok) << zero.error_message;
    EXPECT_NE(sent_with_opcode(transport, DCMT_OP_SET_SETPOINT), nullptr);

    transport.sent_frames.clear();
    const auto moving = call(session, device, 4u,
                             make_args({{"motor1_target", make_int64_val(0)},
                                        {"motor2_target", make_int64_val(0x0100)},
                                        {"loop", make_string_val("speed")}}));
    EXPECT_TRUE(moving.ok) << "motor 2 is not braked: " << moving.error_message;

    transport.sent_frames.clear();
    const auto braked = call(session, device, 4u,
                             make_args({{"motor1_target", make_int64_val(500)},
                                        {"motor2_target", make_int64_val(0)},
                                        {"loop", make_string_val("speed")}}));
    EXPECT_FALSE(braked.ok);
    EXPECT_EQ(braked.error_code, anolis::deviceprovider::v1::Status::CODE_FAILED_PRECONDITION);
    EXPECT_EQ(sent_with_opcode(transport, DCMT_OP_SET_SETPOINT), nullptr);

    // Motor 2 braked: its target is read at offset 5, after target 1.
    script_state_reply(make_closed_speed_payload(0, 0, 0, 0, 0x02u, 0u));
    transport.sent_frames.clear();
    const auto motor2 = call(session, device, 4u,
                             make_args({{"motor1_target", make_int64_val(0)},
                                        {"motor2_target", make_int64_val(0x0100)},
                                        {"loop", make_string_val("speed")}}));
    EXPECT_FALSE(motor2.ok);
    EXPECT_EQ(motor2.error_code, anolis::deviceprovider::v1::Status::CODE_FAILED_PRECONDITION);
    EXPECT_NE(motor2.error_message.find("motor2"), std::string::npos) << motor2.error_message;
    EXPECT_EQ(sent_with_opcode(transport, DCMT_OP_SET_SETPOINT), nullptr);
}

// #265: the brake check's GET_STATE is a side query. When it fails the
// command still goes out, and its success must not arm a recovery, whose
// safe-output pass would then undo the command the call just answered OK.
TEST_F(DcmtAdapterTest, Call_SetOpenLoop_AFailedBrakeCheckArmsNoRecovery) {
    transport.read_replies.erase(DCMT_OP_GET_STATE);  // the brake read fails
    const auto result =
        call(session, device, 1u, make_args({{"motor1_pwm", make_int64_val(200)}, {"motor2_pwm", make_int64_val(0)}}));
    EXPECT_TRUE(result.ok) << result.error_message;
    EXPECT_NE(sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP), nullptr);
    EXPECT_FALSE(session.last_op_failed(0x09));
    EXPECT_FALSE(session.recovery_pending(0x09)) << "a failed brake check armed a recovery";
}

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_ZeroIsSentWhileBraked) {
    // A stop must always go out: safe states and mode hooks send zeros.
    script_state_reply(make_open_loop_payload(0, 0, 0x03u, 0u));
    const auto result =
        call(session, device, 1u, make_args({{"motor1_pwm", make_int64_val(0)}, {"motor2_pwm", make_int64_val(0)}}));

    EXPECT_TRUE(result.ok) << result.error_message;
    EXPECT_NE(sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP), nullptr);
}

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_TheOtherMotorIsNotHeldByThisBrake) {
    script_state_reply(make_open_loop_payload(0, 0, 0x02u, 0u));  // only motor2 braked
    const auto result =
        call(session, device, 1u, make_args({{"motor1_pwm", make_int64_val(100)}, {"motor2_pwm", make_int64_val(0)}}));

    EXPECT_TRUE(result.ok) << result.error_message;
    EXPECT_NE(sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP), nullptr);
}

TEST_F(DcmtAdapterTest, Call_SetOpenLoop_SentWhenTheStateCannotBeRead) {
    // No GET_STATE reply is scripted: the check cannot tell, so the command
    // goes out as it did before the check.
    const auto result =
        call(session, device, 1u, make_args({{"motor1_pwm", make_int64_val(100)}, {"motor2_pwm", make_int64_val(0)}}));

    EXPECT_TRUE(result.ok) << result.error_message;
    EXPECT_NE(sent_with_opcode(transport, DCMT_OP_SET_OPEN_LOOP), nullptr);
}

}  // namespace
}  // namespace anolis_provider_bread::dcmt
