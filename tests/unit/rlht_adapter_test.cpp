#include "devices/rlht/rlht_adapter.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "crumbs/session.hpp"
#include "devices/common/device_adapter.hpp"
#include "devices/common/inventory.hpp"

extern "C" {
#include <bread/bread_faults.h>
#include <bread/bread_watchdog.h>
#include <bread/dcmt_ops.h>
#include <bread/rlht_ops.h>
}

namespace anolis_provider_bread::rlht {
namespace {

// ---------------------------------------------------------------------------
// Minimal scripted transport for adapter tests.
//
// For read_signals (query_read): script a reply by opcode via read_replies.
// For call (session.send): sent frames are recorded in sent_frames.
// ---------------------------------------------------------------------------

class AdapterTestTransport final : public crumbs::Transport {
public:
    // Records all frames passed to send().
    std::vector<std::pair<uint8_t, crumbs::RawFrame>> sent_frames;

    // Script a reply returned by read() for a given pending opcode.
    std::map<uint8_t, crumbs::RawFrame> read_replies;

    // Set to non-Ok to make the next read() fail.
    crumbs::SessionErrorCode read_error = crumbs::SessionErrorCode::Ok;
    // Set to non-Ok to make the next send() fail.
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
// Test fixture
// ---------------------------------------------------------------------------

struct RlhtAdapterTest : public ::testing::Test {
    AdapterTestTransport transport;
    crumbs::Session session{transport, [] {
                                crumbs::SessionOptions opts;
                                opts.bus_path = "/dev/i2c-test";
                                return opts;
                            }()};

    inventory::InventoryDevice device;

    void SetUp() override {
        ASSERT_TRUE(session.open().ok());
        device.address = 0x08;
        device.type = DeviceType::Rlht;
    }

    // Build a 19-byte RLHT GET_STATE payload.
    static std::vector<uint8_t> make_state_payload(uint8_t mode, uint8_t flags, int16_t t1_dc, int16_t t2_dc,
                                                   int16_t sp1_dc, int16_t sp2_dc, uint16_t on1_ms, uint16_t on2_ms,
                                                   uint16_t period1_ms, uint16_t period2_ms, uint8_t tc_select) {
        std::vector<uint8_t> p;
        append_u8(p, mode);
        append_u8(p, flags);
        append_i16_le(p, t1_dc);
        append_i16_le(p, t2_dc);
        append_i16_le(p, sp1_dc);
        append_i16_le(p, sp2_dc);
        append_u16_le(p, on1_ms);
        append_u16_le(p, on2_ms);
        append_u16_le(p, period1_ms);
        append_u16_le(p, period2_ms);
        append_u8(p, tc_select);
        return p;
    }

    void script_state_reply(std::vector<uint8_t> payload) {
        transport.read_replies[RLHT_OP_GET_STATE] =
            crumbs::RawFrame{RLHT_TYPE_ID, RLHT_OP_GET_STATE, std::move(payload)};
    }

    // Build a protobuf Value map from initializer list of {key, Value}.
    static ValueMap make_args(std::initializer_list<std::pair<std::string, anolis::deviceprovider::v1::Value>> pairs) {
        ValueMap m;
        for (const auto &kv : pairs) {
            m[kv.first] = kv.second;
        }
        return m;
    }
};

// ---------------------------------------------------------------------------
// read_signals tests
// ---------------------------------------------------------------------------

TEST_F(RlhtAdapterTest, ReadSignals_EstopCount_EmittedOnlyWithEstopCountCap) {
    std::vector<uint8_t> payload = make_state_payload(RLHT_MODE_OPEN_LOOP, 0, 250, 250, 0, 0, 0, 0, 1000, 1000, 0);
    payload.push_back(9);  // estop_count, appended by firmware advertising RLHT_CAP_ESTOP_COUNT
    script_state_reply(payload);

    // Without the caps bit the byte is not a defined field: no signal.
    device.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS;
    const auto without_cap = read_signals(session, device, {"estop_count"});
    ASSERT_TRUE(without_cap.ok) << without_cap.error_message;
    EXPECT_TRUE(without_cap.values.empty());

    device.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_ESTOP_COUNT;
    const auto with_cap = read_signals(session, device, {"estop_count"});
    ASSERT_TRUE(with_cap.ok) << with_cap.error_message;
    ASSERT_EQ(with_cap.values.size(), 1u);
    EXPECT_EQ(with_cap.values.at(0).signal_id(), "estop_count");
    EXPECT_EQ(with_cap.values.at(0).value().uint64_value(), 9u);
}

TEST_F(RlhtAdapterTest, ReadSignals_EstopCountCap_NineteenBytePayload_ReturnsInternal) {
    // Firmware advertising RLHT_CAP_ESTOP_COUNT must send 20 bytes. A 19-byte
    // reply would decode estop_count as 0, so it is refused, not served.
    const std::vector<uint8_t> payload =
        make_state_payload(RLHT_MODE_OPEN_LOOP, 0, 250, 250, 0, 0, 0, 0, 1000, 1000, 0);
    ASSERT_EQ(payload.size(), 19u);
    script_state_reply(payload);
    device.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS | RLHT_CAP_ESTOP_COUNT;

    const auto result = read_signals(session, device, {"t1_c", "estop_count"});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
    EXPECT_TRUE(result.values.empty());
    EXPECT_EQ(session.stats_for(static_cast<uint8_t>(device.address)).rejected, 1U);
}

TEST_F(RlhtAdapterTest, ReadSignals_NoEstopCountCap_NineteenBytePayload_ServedWithoutEstopCount) {
    // Module major 1 firmware without the caps bit still sends 19 bytes and is
    // served; estop_count is not reported for it.
    const std::vector<uint8_t> payload =
        make_state_payload(RLHT_MODE_OPEN_LOOP, 0, 250, 250, 0, 0, 0, 0, 1000, 1000, 0);
    ASSERT_EQ(payload.size(), 19u);
    script_state_reply(payload);
    device.capability_profile.flags = RLHT_CAP_BASELINE_FLAGS;

    const auto result = read_signals(session, device, {"t1_c", "estop_count"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 1u);
    EXPECT_EQ(result.values.at(0).signal_id(), "t1_c");
    EXPECT_EQ(session.stats_for(static_cast<uint8_t>(device.address)).rejected, 0U);
}

TEST_F(RlhtAdapterTest, ReadSignals_ClosedLoopState_ReturnsAllSignals) {
    // 250.5°C, 251.0°C, setpoints 200.0/201.0, period 5000/6000 ms
    // flags: relay1 on, estop off
    script_state_reply(make_state_payload(RLHT_MODE_CLOSED_LOOP, RLHT_FLAG_RELAY1_ON, 2505,
                                          2510,        // t1=250.5°C, t2=251.0°C (deci-C)
                                          2000, 2010,  // sp1=200.0°C, sp2=201.0°C
                                          500, 600,    // on1_ms, on2_ms
                                          5000, 6000,  // period1_ms, period2_ms
                                          0x00));

    // Request the full surface explicitly to verify every field decodes (the
    // default set is curated; see ReadSignals_DefaultSet_IsCuratedSubset).
    const auto result = read_signals(session, device,
                                     {"mode", "t1_c", "t2_c", "setpoint1_c", "setpoint2_c", "period1_ms", "period2_ms",
                                      "relay1_on", "relay2_on", "estop"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 10u);

    const auto find = [&](const std::string &id) -> const anolis::deviceprovider::v1::SignalValue * {
        for (const auto &sv : result.values) {
            if (sv.signal_id() == id) return &sv;
        }
        return nullptr;
    };

    const auto *mode_sv = find("mode");
    ASSERT_NE(mode_sv, nullptr);
    EXPECT_EQ(mode_sv->value().string_value(), "closed_loop");

    const auto *t1_sv = find("t1_c");
    ASSERT_NE(t1_sv, nullptr);
    EXPECT_NEAR(t1_sv->value().double_value(), 250.5, 0.01);

    const auto *t2_sv = find("t2_c");
    ASSERT_NE(t2_sv, nullptr);
    EXPECT_NEAR(t2_sv->value().double_value(), 251.0, 0.01);

    const auto *sp1_sv = find("setpoint1_c");
    ASSERT_NE(sp1_sv, nullptr);
    EXPECT_NEAR(sp1_sv->value().double_value(), 200.0, 0.01);

    const auto *period1_sv = find("period1_ms");
    ASSERT_NE(period1_sv, nullptr);
    EXPECT_EQ(period1_sv->value().uint64_value(), 5000u);

    const auto *period2_sv = find("period2_ms");
    ASSERT_NE(period2_sv, nullptr);
    EXPECT_EQ(period2_sv->value().uint64_value(), 6000u);

    const auto *relay1_sv = find("relay1_on");
    ASSERT_NE(relay1_sv, nullptr);
    EXPECT_TRUE(relay1_sv->value().bool_value());

    const auto *relay2_sv = find("relay2_on");
    ASSERT_NE(relay2_sv, nullptr);
    EXPECT_FALSE(relay2_sv->value().bool_value());

    const auto *estop_sv = find("estop");
    ASSERT_NE(estop_sv, nullptr);
    EXPECT_FALSE(estop_sv->value().bool_value());
}

TEST_F(RlhtAdapterTest, ReadSignals_OnTimesAndThermocoupleSelects_DecodedFromGetState) {
    // tc_select packs channel 1's thermocouple in bits 0-1 and channel 2's in
    // bits 2-3 (bread-crumbs-contracts rlht_ops.h). 0x06: channel 1 follows
    // thermocouple 2, channel 2 follows thermocouple 1 — the swapped mapping, so
    // a decoder reading the wrong bits cannot pass.
    script_state_reply(make_state_payload(RLHT_MODE_CLOSED_LOOP, RLHT_FLAG_RELAY1_ON, 2505, 2510, 2000, 2010,
                                          4321,        // on1_ms
                                          65535,       // on2_ms: full u16 range survives
                                          5000, 6000,  // period1_ms, period2_ms
                                          0x06));

    const auto result =
        read_signals(session, device, {"on1_ms", "on2_ms", "channel1_thermocouple", "channel2_thermocouple"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 4u);
    EXPECT_EQ(result.values.at(0).signal_id(), "on1_ms");
    EXPECT_EQ(result.values.at(0).value().uint64_value(), 4321u);
    EXPECT_EQ(result.values.at(1).signal_id(), "on2_ms");
    EXPECT_EQ(result.values.at(1).value().uint64_value(), 65535u);
    EXPECT_EQ(result.values.at(2).signal_id(), "channel1_thermocouple");
    EXPECT_EQ(result.values.at(2).value().uint64_value(), 2u);
    EXPECT_EQ(result.values.at(3).signal_id(), "channel2_thermocouple");
    EXPECT_EQ(result.values.at(3).value().uint64_value(), 1u);
    for (const auto &sv : result.values) {
        EXPECT_EQ(sv.quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK) << sv.signal_id();
    }
}

TEST_F(RlhtAdapterTest, ReadSignals_ThermocoupleSelectOutsideOneToTwo_RawValueWithFaultQuality) {
    // 0x0C: channel 1's bits read 0, channel 2's read 3. Neither names a
    // thermocouple, so each carries QUALITY_FAULT, as #109 marks the temperature
    // sentinel, but keeps its raw value (the sentinel is replaced with 0.0). The
    // in-range on-time is unaffected.
    script_state_reply(
        make_state_payload(RLHT_MODE_CLOSED_LOOP, 0x00, 2505, 2510, 2000, 2010, 700, 0, 5000, 6000, 0x0C));

    const auto result = read_signals(session, device, {"on1_ms", "channel1_thermocouple", "channel2_thermocouple"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 3u);
    EXPECT_EQ(result.values.at(0).signal_id(), "on1_ms");
    EXPECT_EQ(result.values.at(0).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_EQ(result.values.at(1).signal_id(), "channel1_thermocouple");
    EXPECT_EQ(result.values.at(1).value().uint64_value(), 0u);
    EXPECT_EQ(result.values.at(1).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_FAULT);
    EXPECT_EQ(result.values.at(2).signal_id(), "channel2_thermocouple");
    EXPECT_EQ(result.values.at(2).value().uint64_value(), 3u);
    EXPECT_EQ(result.values.at(2).quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_FAULT);
}

TEST_F(RlhtAdapterTest, ReadSignals_OpenLoopState_ReturnsOpenLoopMode) {
    script_state_reply(make_state_payload(RLHT_MODE_OPEN_LOOP, RLHT_FLAG_ESTOP, 0, 0, 0, 0, 0, 0, 1000, 1000, 0x00));

    // mode/estop are not in the curated default set, so request them explicitly.
    const auto result = read_signals(session, device, {"mode", "estop"});

    ASSERT_TRUE(result.ok);
    const auto &mode_sv = result.values.at(0);
    EXPECT_EQ(mode_sv.value().string_value(), "open_loop");

    // estop flag should be set
    for (const auto &sv : result.values) {
        if (sv.signal_id() == "estop") {
            EXPECT_TRUE(sv.value().bool_value());
        }
    }
}

TEST_F(RlhtAdapterTest, ReadSignals_DefaultSet_IsCuratedSubset) {
    // [§7.2] empty signal_ids returns the curated default: measured temperatures
    // + relay states (no mode/setpoints/periods/estop).
    script_state_reply(make_state_payload(RLHT_MODE_CLOSED_LOOP, RLHT_FLAG_RELAY1_ON, 2505, 2510, 2000, 2010, 500, 600,
                                          5000, 6000, 0x00));

    const auto result = read_signals(session, device, {});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 4u);
    EXPECT_EQ(result.values.at(0).signal_id(), "t1_c");
    EXPECT_EQ(result.values.at(1).signal_id(), "t2_c");
    EXPECT_EQ(result.values.at(2).signal_id(), "relay1_on");
    EXPECT_EQ(result.values.at(3).signal_id(), "relay2_on");
}

TEST_F(RlhtAdapterTest, ReadSignals_SubsetRequest_ReturnsOnlyRequestedSignals) {
    script_state_reply(make_state_payload(RLHT_MODE_CLOSED_LOOP, 0x00, 1000, 1010, 950, 960, 0, 0, 2000, 2000, 0x00));

    const auto result = read_signals(session, device, {"t1_c", "t2_c"});

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.values.size(), 2u);
    EXPECT_EQ(result.values.at(0).signal_id(), "t1_c");
    EXPECT_EQ(result.values.at(1).signal_id(), "t2_c");
    EXPECT_NEAR(result.values.at(0).value().double_value(), 100.0, 0.01);
    EXPECT_NEAR(result.values.at(1).value().double_value(), 101.0, 0.01);
}

TEST_F(RlhtAdapterTest, ReadSignals_NegativeTemperature_ParsedCorrectly) {
    // -45.3°C = -453 deci-C
    script_state_reply(
        make_state_payload(RLHT_MODE_CLOSED_LOOP, 0x00, static_cast<int16_t>(-453), 0, 0, 0, 0, 0, 1000, 1000, 0x00));

    const auto result = read_signals(session, device, {"t1_c"});

    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.values.size(), 1u);
    EXPECT_NEAR(result.values.at(0).value().double_value(), -45.3, 0.01);
}

TEST_F(RlhtAdapterTest, ReadSignals_OpenThermocoupleSentinel_FaultQualityNotFabricatedTemp) {
    // Firmware sends BREAD_INVALID_I16 for an open thermocouple (isnan on the
    // slice). The adapter must not divide the sentinel into -3276.8 C with
    // quality OK (#109): the signal carries QUALITY_FAULT and a placeholder 0.
    script_state_reply(make_state_payload(RLHT_MODE_CLOSED_LOOP, 0x00, 2505,
                                          BREAD_INVALID_I16,  // t2: open thermocouple
                                          2000, 2010, 500, 600, 5000, 6000, 0x00));

    const auto result = read_signals(session, device, {"t1_c", "t2_c"});

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 2u);

    const auto find = [&](const std::string &id) -> const anolis::deviceprovider::v1::SignalValue * {
        for (const auto &sv : result.values) {
            if (sv.signal_id() == id) return &sv;
        }
        return nullptr;
    };

    const auto *t1 = find("t1_c");
    ASSERT_NE(t1, nullptr);
    EXPECT_EQ(t1->quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_OK);
    EXPECT_DOUBLE_EQ(t1->value().double_value(), 250.5);

    const auto *t2 = find("t2_c");
    ASSERT_NE(t2, nullptr);
    EXPECT_EQ(t2->quality(), anolis::deviceprovider::v1::SignalValue::QUALITY_FAULT);
    EXPECT_DOUBLE_EQ(t2->value().double_value(), 0.0);
}

TEST_F(RlhtAdapterTest, ReadSignals_SessionReadFails_ReturnsUnavailable) {
    transport.read_error = crumbs::SessionErrorCode::ReadFailed;

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_UNAVAILABLE);
}

TEST_F(RlhtAdapterTest, ReadSignals_SessionTimesOut_ReturnsDeadlineExceeded) {
    transport.read_error = crumbs::SessionErrorCode::Timeout;

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_DEADLINE_EXCEEDED);
}

TEST_F(RlhtAdapterTest, ReadSignals_TruncatedPayload_ReturnsInternal) {
    // Only 5 bytes — far too short for a valid RLHT state frame
    transport.read_replies[RLHT_OP_GET_STATE] =
        crumbs::RawFrame{RLHT_TYPE_ID, RLHT_OP_GET_STATE, {0x00, 0x00, 0x00, 0x00, 0x00}};

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

TEST_F(RlhtAdapterTest, ReadSignals_WrongTypeId_ReturnsInternal) {
    transport.read_replies[RLHT_OP_GET_STATE] =
        crumbs::RawFrame{0x99u, RLHT_OP_GET_STATE, make_state_payload(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)};

    const auto result = read_signals(session, device, {});

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INTERNAL);
}

TEST_F(RlhtAdapterTest, ReadSignals_RejectedHeader_IsCountedBesideIoOk) {
    transport.read_replies[RLHT_OP_GET_STATE] =
        crumbs::RawFrame{0x99u, RLHT_OP_GET_STATE, make_state_payload(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)};

    const auto result = read_signals(session, device, {});
    ASSERT_FALSE(result.ok);

    const auto stats = session.stats_for(static_cast<uint8_t>(device.address));
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.failed, 0U);
    EXPECT_EQ(stats.rejected, 1U);
}

TEST_F(RlhtAdapterTest, ReadSignals_MalformedPayload_IsCountedAsRejected) {
    transport.read_replies[RLHT_OP_GET_STATE] =
        crumbs::RawFrame{RLHT_TYPE_ID, RLHT_OP_GET_STATE, {0x00, 0x00, 0x00, 0x00, 0x00}};

    const auto result = read_signals(session, device, {});
    ASSERT_FALSE(result.ok);

    EXPECT_EQ(session.stats_for(static_cast<uint8_t>(device.address)).rejected, 1U);
}

// ---------------------------------------------------------------------------
// call tests
// ---------------------------------------------------------------------------

// With no session the provider started not ready, and the message says so
// instead of blaming the build (#200).
TEST_F(RlhtAdapterTest, Call_WithNoSession_IsUnavailableBecauseTheProviderIsNotReady) {
    const auto result = anolis_provider_bread::call(adapter_for(DeviceType::Rlht), nullptr, device, 7, {});
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_UNAVAILABLE);
    EXPECT_NE(result.error_message.find("provider not ready"), std::string::npos) << result.error_message;
}

TEST_F(RlhtAdapterTest, Call_SetMode_ClosedLoop_SendsCorrectFrame) {
    const auto args = make_args({{"mode", make_string_val("closed_loop")}});

    const auto result = call(session, device, 1u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    const auto &f = transport.sent_frames.at(0).second;
    EXPECT_EQ(f.type_id, static_cast<uint8_t>(RLHT_TYPE_ID));
    EXPECT_EQ(f.opcode, static_cast<uint8_t>(RLHT_OP_SET_MODE));
    ASSERT_EQ(f.payload.size(), 1u);
    EXPECT_EQ(f.payload.at(0), static_cast<uint8_t>(RLHT_MODE_CLOSED_LOOP));
}

TEST_F(RlhtAdapterTest, Call_SetMode_OpenLoop_SendsCorrectByte) {
    const auto args = make_args({{"mode", make_string_val("open_loop")}});

    const auto result = call(session, device, 1u, args);

    ASSERT_TRUE(result.ok);
    EXPECT_EQ(transport.sent_frames.at(0).second.payload.at(0), static_cast<uint8_t>(RLHT_MODE_OPEN_LOOP));
}

TEST_F(RlhtAdapterTest, Call_SetMode_InvalidMode_ReturnsInvalidArgument) {
    const auto args = make_args({{"mode", make_string_val("turbo")}});

    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
}

TEST_F(RlhtAdapterTest, Call_SetSetpoints_SendsCorrectPayload) {
    // 185.5°C and 190.0°C → 1855 and 1900 deci-C
    const auto args = make_args({
        {"setpoint1_c", make_double_val(185.5)},
        {"setpoint2_c", make_double_val(190.0)},
    });

    const auto result = call(session, device, 2u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 4u);
    EXPECT_EQ(transport.sent_frames.at(0).second.opcode, static_cast<uint8_t>(RLHT_OP_SET_SETPOINTS));

    // Decode i16 little-endian
    int16_t sp1 = 0, sp2 = 0;
    read_i16_le(payload, 0u, sp1);
    read_i16_le(payload, 2u, sp2);
    EXPECT_EQ(sp1, 1855);
    EXPECT_EQ(sp2, 1900);
}

TEST_F(RlhtAdapterTest, Call_SetSetpoints_OutOfRange_ReturnsOutOfRange) {
    const auto args = make_args({
        {"setpoint1_c", make_double_val(4000.0)},
        {"setpoint2_c", make_double_val(25.0)},
    });

    const auto result = call(session, device, 2u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_EQ(result.error_message, "setpoint values must be in [-3276.7, 3276.7] C");
}

// #285: -3276.8 C is deci -32768, BREAD_INVALID_I16, the "no reading"
// sentinel, so it is refused; -3276.7 is the lowest setpoint sent.
TEST_F(RlhtAdapterTest, Call_SetSetpoints_TheSentinelIsRefusedAndOneAboveIsSent) {
    const auto sentinel = make_args({
        {"setpoint1_c", make_double_val(-3276.8)},
        {"setpoint2_c", make_double_val(0.0)},
    });
    const size_t before = transport.sent_frames.size();
    const auto refused = call(session, device, 2u, sentinel);
    EXPECT_FALSE(refused.ok);
    EXPECT_EQ(refused.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_EQ(transport.sent_frames.size(), before);

    const auto lowest = make_args({
        {"setpoint1_c", make_double_val(0.0)},
        {"setpoint2_c", make_double_val(-3276.7)},
    });
    const auto sent = call(session, device, 2u, lowest);
    ASSERT_TRUE(sent.ok) << sent.error_message;
    int16_t sp2 = 0;
    read_i16_le(transport.sent_frames.back().second.payload, 2u, sp2);
    EXPECT_EQ(sp2, -32767);
}

TEST_F(RlhtAdapterTest, Call_SetPidX10_ValidArgs_SendsSixBytes) {
    const auto args = make_args({
        {"kp1_x10", make_uint64_val(10u)},
        {"ki1_x10", make_uint64_val(5u)},
        {"kd1_x10", make_uint64_val(2u)},
        {"kp2_x10", make_uint64_val(12u)},
        {"ki2_x10", make_uint64_val(6u)},
        {"kd2_x10", make_uint64_val(3u)},
    });

    const auto result = call(session, device, 3u, args);

    ASSERT_TRUE(result.ok);
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 6u);
    EXPECT_EQ(payload.at(0), 10u);
    EXPECT_EQ(payload.at(3), 12u);
}

// #217: set_pid_x1000 (9) sends the 12-byte SET_PID, six u16 gains x1000
// little-endian in kp1, ki1, kd1, kp2, ki2, kd2 order; above 65535 is refused.
TEST_F(RlhtAdapterTest, Call_SetPidX1000_SendsTwelveBytes) {
    const uint64_t gains[] = {1500u, 25u, 0u, 65535u, 300u, 7u};
    const char *names[] = {"kp1_x1000", "ki1_x1000", "kd1_x1000", "kp2_x1000", "ki2_x1000", "kd2_x1000"};
    ValueMap args;
    for (int i = 0; i < 6; ++i) {
        args[names[i]] = make_uint64_val(gains[i]);
    }

    const auto result = call(session, device, 9u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    const auto &frame = transport.sent_frames.at(0).second;
    EXPECT_EQ(frame.opcode, RLHT_OP_SET_PID);
    ASSERT_EQ(frame.payload.size(), RLHT_SET_PID_X1000_PAYLOAD_LEN);
    for (int i = 0; i < 6; ++i) {
        uint16_t sent = 0;
        read_u16_le(frame.payload, 2 * static_cast<size_t>(i), sent);
        EXPECT_EQ(sent, gains[i]) << names[i];
    }

    ValueMap missing = args;
    missing.erase("ki2_x1000");
    crumbs::RawFrame unsent;
    const auto incomplete = build_frame(9u, missing, unsent);
    EXPECT_FALSE(incomplete.ok);
    EXPECT_EQ(incomplete.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);

    args["kd2_x1000"] = make_uint64_val(65536u);
    crumbs::RawFrame refused;
    const auto too_large = build_frame(9u, args, refused);
    EXPECT_FALSE(too_large.ok);
    EXPECT_EQ(too_large.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
}

// #217: set_pid_pct_x100 (10) sends SET_PID_PCT, byte for byte what the
// contracts' rlht_send_set_pid_pct sends; above 65535 is refused, nothing sent.
TEST_F(RlhtAdapterTest, Call_SetPidPct_SendsTheContractsPayload) {
    const uint64_t gains[] = {2550u, 10u, 0u, 65535u, 300u, 7u};
    const char *names[] = {"kp1_x100", "ki1_x100", "kd1_x100", "kp2_x100", "ki2_x100", "kd2_x100"};
    ValueMap args;
    for (int i = 0; i < 6; ++i) {
        args[names[i]] = make_uint64_val(gains[i]);
    }

    const auto result = call(session, device, 10u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    const auto &frame = transport.sent_frames.at(0).second;
    EXPECT_EQ(frame.opcode, RLHT_OP_SET_PID_PCT);
    crumbs_message_t expected;
    crumbs_msg_init(&expected, RLHT_TYPE_ID, RLHT_OP_SET_PID_PCT);
    const rlht_set_pid_pct_t v{2550u, 10u, 0u, 65535u, 300u, 7u};
    ASSERT_EQ(rlht_set_pid_pct_pack(&expected, &v), 0);
    ASSERT_EQ(frame.payload.size(), RLHT_SET_PID_PCT_PAYLOAD_LEN);
    EXPECT_EQ(frame.payload, std::vector<uint8_t>(expected.data, expected.data + expected.data_len));
    for (int i = 0; i < 6; ++i) {
        uint16_t sent = 0;
        read_u16_le(frame.payload, 2 * static_cast<size_t>(i), sent);
        EXPECT_EQ(sent, gains[i]) << names[i];
    }

    ValueMap missing = args;
    missing.erase("ki2_x100");
    crumbs::RawFrame unsent;
    const auto incomplete = build_frame(10u, missing, unsent);
    EXPECT_FALSE(incomplete.ok);
    EXPECT_EQ(incomplete.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);

    for (const char *name : names) {
        ValueMap big = args;
        big[name] = make_uint64_val(65536u);
        const size_t before = transport.sent_frames.size();
        const auto too_large = call(session, device, 10u, big);
        EXPECT_FALSE(too_large.ok) << name;
        EXPECT_EQ(too_large.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE) << name;
        EXPECT_EQ(transport.sent_frames.size(), before) << name;
    }
}

TEST_F(RlhtAdapterTest, Call_SetPidX10_ValueTooLarge_ReturnsOutOfRange) {
    const auto args = make_args({
        {"kp1_x10", make_uint64_val(256u)},  // > 255
        {"ki1_x10", make_uint64_val(0u)},
        {"kd1_x10", make_uint64_val(0u)},
        {"kp2_x10", make_uint64_val(0u)},
        {"ki2_x10", make_uint64_val(0u)},
        {"kd2_x10", make_uint64_val(0u)},
    });

    const auto result = call(session, device, 3u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
}

TEST_F(RlhtAdapterTest, Call_SetPeriodsMs_SendsFourBytes) {
    const auto args = make_args({
        {"period1_ms", make_uint64_val(5000u)},
        {"period2_ms", make_uint64_val(6000u)},
    });

    const auto result = call(session, device, 4u, args);

    ASSERT_TRUE(result.ok);
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 4u);
    uint16_t p1 = 0, p2 = 0;
    read_u16_le(payload, 0u, p1);
    read_u16_le(payload, 2u, p2);
    EXPECT_EQ(p1, 5000u);
    EXPECT_EQ(p2, 6000u);
}

TEST_F(RlhtAdapterTest, Call_SetPeriodsMs_AtBounds_SendsThem) {
    const auto args = make_args({
        {"period1_ms", make_uint64_val(100u)},
        {"period2_ms", make_uint64_val(10000u)},
    });

    const auto result = call(session, device, 4u, args);

    ASSERT_TRUE(result.ok);
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 4u);
    uint16_t p1 = 0, p2 = 0;
    read_u16_le(payload, 0u, p1);
    read_u16_le(payload, 2u, p2);
    EXPECT_EQ(p1, 100u);
    EXPECT_EQ(p2, 10000u);
}

// Slice_RLHT clamps a period outside 100-10000 ms instead of using it, so the
// call is refused before a frame goes out (#162).
TEST_F(RlhtAdapterTest, Call_SetPeriodsMs_OutsideRange_ReturnsOutOfRangeAndSendsNothing) {
    const std::vector<std::pair<uint64_t, uint64_t>> cases = {
        {99u, 5000u}, {5000u, 99u}, {10001u, 5000u}, {5000u, 10001u}, {0u, 5000u}, {65535u, 5000u},
    };
    for (const auto &[p1, p2] : cases) {
        SCOPED_TRACE(std::to_string(p1) + ", " + std::to_string(p2));
        transport.sent_frames.clear();
        const auto args = make_args({
            {"period1_ms", make_uint64_val(p1)},
            {"period2_ms", make_uint64_val(p2)},
        });

        const auto result = call(session, device, 4u, args);

        EXPECT_FALSE(result.ok);
        EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
        EXPECT_EQ(result.error_message, "period values must be in [100, 10000] ms");
        EXPECT_TRUE(transport.sent_frames.empty());
    }
}

TEST_F(RlhtAdapterTest, Call_SetTcSelect_SendsEachChannelsThermocouple) {
    const auto args = make_args({
        {"channel1_thermocouple", make_uint64_val(2u)},
        {"channel2_thermocouple", make_uint64_val(1u)},
    });

    const auto result = call(session, device, 5u, args);

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    const auto &f = transport.sent_frames.at(0).second;
    EXPECT_EQ(f.opcode, static_cast<uint8_t>(RLHT_OP_SET_TC_SELECT));
    ASSERT_EQ(f.payload.size(), 2u);
    EXPECT_EQ(f.payload.at(0), 2u);
    EXPECT_EQ(f.payload.at(1), 1u);
}

// Slice_RLHT refuses a selection other than 1 or 2 (BREAD_REFUSE_UNDEFINED_VALUE),
// so the call is refused before a frame goes out (#221).
TEST_F(RlhtAdapterTest, Call_SetTcSelect_OutsideOneToTwo_ReturnsOutOfRangeAndSendsNothing) {
    const std::vector<std::pair<uint64_t, uint64_t>> cases = {
        {0u, 1u}, {1u, 0u}, {3u, 2u}, {2u, 3u}, {255u, 1u}, {1u, 256u},
    };
    for (const auto &[tc1, tc2] : cases) {
        SCOPED_TRACE(std::to_string(tc1) + ", " + std::to_string(tc2));
        transport.sent_frames.clear();
        const auto args = make_args({
            {"channel1_thermocouple", make_uint64_val(tc1)},
            {"channel2_thermocouple", make_uint64_val(tc2)},
        });

        const auto result = call(session, device, 5u, args);

        EXPECT_FALSE(result.ok);
        EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
        EXPECT_EQ(result.error_message, "thermocouple values must be 1 or 2");
        EXPECT_TRUE(transport.sent_frames.empty());
    }
}

TEST_F(RlhtAdapterTest, Call_SetTcSelect_FormerArgNames_ReturnsInvalidArgument) {
    const auto args = make_args({
        {"tc1_index", make_uint64_val(1u)},
        {"tc2_index", make_uint64_val(2u)},
    });

    const auto result = call(session, device, 5u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST_F(RlhtAdapterTest, Call_SetOpenDutyPct_ValidRange_SendsTwoBytes) {
    const auto args = make_args({
        {"duty1_pct", make_uint64_val(75u)},
        {"duty2_pct", make_uint64_val(50u)},
    });

    const auto result = call(session, device, 6u, args);

    ASSERT_TRUE(result.ok);
    const auto &payload = transport.sent_frames.at(0).second.payload;
    ASSERT_EQ(payload.size(), 2u);
    EXPECT_EQ(payload.at(0), 75u);
    EXPECT_EQ(payload.at(1), 50u);
}

TEST_F(RlhtAdapterTest, Call_SetOpenDutyPct_Over100_ReturnsOutOfRange) {
    const auto args = make_args({
        {"duty1_pct", make_uint64_val(101u)},
        {"duty2_pct", make_uint64_val(50u)},
    });

    const auto result = call(session, device, 6u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_OUT_OF_RANGE);
    EXPECT_TRUE(transport.sent_frames.empty());
}

TEST_F(RlhtAdapterTest, Call_MissingRequiredArg_ReturnsInvalidArgument) {
    // set_setpoints: only provide one of the two required args
    const auto args = make_args({
        {"setpoint1_c", make_double_val(100.0)},
        // setpoint2_c is missing
    });

    const auto result = call(session, device, 2u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_INVALID_ARGUMENT);
}

TEST_F(RlhtAdapterTest, Call_UnknownFunctionId_ReturnsNotFound) {
    const auto args = make_args({});

    const auto result = call(session, device, 99u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_NOT_FOUND);
}

TEST_F(RlhtAdapterTest, Call_SendFails_ReturnsUnavailable) {
    transport.send_error = crumbs::SessionErrorCode::WriteFailed;

    const auto args = make_args({{"mode", make_string_val("closed_loop")}});
    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_UNAVAILABLE);
}

TEST_F(RlhtAdapterTest, Call_SendTimesOut_ReturnsDeadlineExceeded) {
    transport.send_error = crumbs::SessionErrorCode::Timeout;

    const auto args = make_args({{"mode", make_string_val("closed_loop")}});
    const auto result = call(session, device, 1u, args);

    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.error_code, anolis::deviceprovider::v1::Status::CODE_DEADLINE_EXCEEDED);
}

TEST_F(RlhtAdapterTest, Call_ClearWatchdogTrip_SendsEmptyClearFrame) {
    const auto result = call(session, device, 7u, make_args({}));

    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(transport.sent_frames.size(), 1u);
    EXPECT_EQ(transport.sent_frames[0].first, 0x08u);
    const crumbs::RawFrame &frame = transport.sent_frames[0].second;
    EXPECT_EQ(frame.type_id, RLHT_TYPE_ID);
    EXPECT_EQ(frame.opcode, BREAD_OP_CLEAR_WATCHDOG_TRIP);
    EXPECT_EQ(frame.opcode, 0x7Cu);
    EXPECT_TRUE(frame.payload.empty());
}

}  // namespace

// #217: as on DCMT, the faults signal is RLHT's GET_FAULTS bits, on firmware
// advertising RLHT_CAP_FAULTS, and clear_faults (8) sends an empty clear.
// #217: a faults reply that is not this device's GET_FAULTS, carries no
// bits, or never comes reads with QUALITY_UNKNOWN, never as 0 faults OK; the
// signal is left out without the capability or when not asked for.
TEST_F(RlhtAdapterTest, ReadSignals_Faults_AnUnreadableReplyIsUnknown) {
    using anolis::deviceprovider::v1::SignalValue;
    script_state_reply(make_state_payload(RLHT_MODE_OPEN_LOOP, 0, 250, 250, 0, 0, 0, 0, 1000, 1000, 0x09));
    const auto faults_of = [&](const std::vector<std::string> &ids) -> const SignalValue * {
        static AdapterReadResult last;
        last = read_signals(session, device, ids);
        EXPECT_TRUE(last.ok) << last.error_message;
        for (const auto &value : last.values) {
            if (value.signal_id() == "faults") {
                return &value;
            }
        }
        return nullptr;
    };
    transport.read_replies[BREAD_OP_GET_FAULTS] = crumbs::RawFrame{RLHT_TYPE_ID, BREAD_OP_GET_FAULTS, {0x01}};
    EXPECT_EQ(faults_of({"faults"}), nullptr) << "not advertised";

    device.capability_profile.flags = RLHT_CAP_FAULTS;
    EXPECT_EQ(faults_of({}), nullptr) << "not in the default set";
    const SignalValue *read = faults_of({"faults"});
    ASSERT_NE(read, nullptr);
    EXPECT_EQ(read->quality(), SignalValue::QUALITY_OK);

    for (const auto &[why, reply] : std::initializer_list<std::pair<const char *, crumbs::RawFrame>>{
             {"another type's reply", crumbs::RawFrame{DCMT_TYPE_ID, BREAD_OP_GET_FAULTS, {0x01}}},
             {"another opcode", crumbs::RawFrame{RLHT_TYPE_ID, BREAD_OP_GET_WATCHDOG, {0x01}}},
             {"no bits", crumbs::RawFrame{RLHT_TYPE_ID, BREAD_OP_GET_FAULTS, {}}}}) {
        SCOPED_TRACE(why);
        transport.read_replies[BREAD_OP_GET_FAULTS] = reply;
        const SignalValue *bad = faults_of({"faults"});
        ASSERT_NE(bad, nullptr);
        EXPECT_EQ(bad->quality(), SignalValue::QUALITY_UNKNOWN);
    }
    transport.read_replies.erase(BREAD_OP_GET_FAULTS);
    const SignalValue *missing = faults_of({"faults"});
    ASSERT_NE(missing, nullptr);
    EXPECT_EQ(missing->quality(), SignalValue::QUALITY_UNKNOWN);
    EXPECT_EQ(missing->value().uint64_value(), 0u);
    // #265: GET_FAULTS is a side query, so its failure arms no recovery with
    // the next good read, which would re-drive the safe outputs mid-run.
    EXPECT_FALSE(session.last_op_failed(0x08));
    ASSERT_TRUE(read_signals(session, device, {"mode"}).ok);
    EXPECT_FALSE(session.recovery_pending(0x08));
}

TEST_F(RlhtAdapterTest, ReadSignals_FaultsAndBuildFrame_ClearFaults) {
    script_state_reply(make_state_payload(RLHT_MODE_OPEN_LOOP, 0, 250, 250, 0, 0, 0, 0, 1000, 1000, 0x09));
    transport.read_replies[BREAD_OP_GET_FAULTS] =
        crumbs::RawFrame{RLHT_TYPE_ID, BREAD_OP_GET_FAULTS, {RLHT_FAULT_H1_OVERTEMP | RLHT_FAULT_H2_SENSOR}};
    device.capability_profile.flags = RLHT_CAP_FAULTS;

    const auto result = read_signals(session, device, {"faults"});
    ASSERT_TRUE(result.ok) << result.error_message;
    ASSERT_EQ(result.values.size(), 1u);
    EXPECT_EQ(result.values.at(0).value().uint64_value(), RLHT_FAULT_H1_OVERTEMP | RLHT_FAULT_H2_SENSOR);

    crumbs::RawFrame frame;
    ASSERT_TRUE(build_frame(8, {}, frame).ok);
    EXPECT_EQ(frame.opcode, BREAD_OP_CLEAR_FAULTS);
    EXPECT_TRUE(frame.payload.empty());
}

}  // namespace anolis_provider_bread::rlht
