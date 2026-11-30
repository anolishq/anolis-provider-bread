#include <gtest/gtest.h>

#include <cerrno>
#include <deque>
#include <utility>
#include <vector>

#include "crumbs/session.hpp"

namespace anolis_provider_bread::crumbs {
namespace {

class FakeTransport final : public Transport {
public:
    struct ReadAction {
        SessionStatus status = SessionStatus::success();
        RawFrame frame;
    };

    SessionStatus open(const SessionOptions &options) override {
        ++open_calls;
        last_open_options = options;
        if (!open_result) {
            open_state = false;
            return open_result;
        }
        open_state = true;
        return open_result;
    }

    void close() noexcept override {
        ++close_calls;
        open_state = false;
    }

    bool is_open() const override { return open_state; }

    SessionStatus scan(const ScanOptions &, std::vector<ScanResult> &out) override {
        ++scan_calls;
        if (scan_actions.empty()) {
            out = scan_results;
            return SessionStatus::success();
        }

        const SessionStatus status = scan_actions.front();
        scan_actions.pop_front();
        if (status) {
            out = scan_results;
        }
        return status;
    }

    SessionStatus send(uint8_t address, const RawFrame &frame) override {
        ++send_calls;
        sent_addresses.push_back(address);
        sent_frames.push_back(frame);
        if (send_actions.empty()) {
            return SessionStatus::success();
        }

        const SessionStatus status = send_actions.front();
        send_actions.pop_front();
        return status;
    }

    SessionStatus read(uint8_t address, RawFrame &frame, uint32_t timeout_us) override {
        ++read_calls;
        read_addresses.push_back(address);
        read_timeouts.push_back(timeout_us);
        if (read_actions.empty()) {
            return SessionStatus::failure(SessionErrorCode::ReadFailed, "no fake read action configured");
        }

        ReadAction action = read_actions.front();
        read_actions.pop_front();
        if (action.status) {
            frame = action.frame;
        }
        return action.status;
    }

    void delay_us(uint32_t delay_us) override { delays.push_back(delay_us); }

    SessionStatus open_result = SessionStatus::success();
    bool open_state = false;
    int open_calls = 0;
    int close_calls = 0;
    int scan_calls = 0;
    int send_calls = 0;
    int read_calls = 0;
    SessionOptions last_open_options;
    std::deque<SessionStatus> scan_actions;
    std::deque<SessionStatus> send_actions;
    std::deque<ReadAction> read_actions;
    std::vector<ScanResult> scan_results;
    std::vector<uint8_t> sent_addresses;
    std::vector<RawFrame> sent_frames;
    std::vector<uint8_t> read_addresses;
    std::vector<uint32_t> read_timeouts;
    std::vector<uint32_t> delays;
};

TEST(CrumbsSessionTest, BuildsSessionOptionsFromProviderConfig) {
    ProviderConfig config;
    config.bus_path = "/dev/i2c-1";
    config.query_delay_us = 12000;
    config.timeout_ms = 250;
    config.retry_count = 4;

    const SessionOptions options = make_session_options(config);
    EXPECT_EQ(options.bus_path, "/dev/i2c-1");
    EXPECT_EQ(options.query_delay_us, 12000U);
    EXPECT_EQ(options.timeout_ms, 250U);
    EXPECT_EQ(options.retry_count, 4);
}

TEST(CrumbsSessionTest, OpensTransportWithConfiguredOptions) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 2});

    const SessionStatus status = session.open();
    ASSERT_TRUE(status);
    EXPECT_TRUE(session.is_open());
    EXPECT_EQ(transport.open_calls, 1);
    EXPECT_EQ(transport.last_open_options.bus_path, "/dev/i2c-1");
}

TEST(CrumbsSessionTest, QueryReadRetriesWholeOperationOnRetryableFailure) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 15000u, 100u, 2});
    ASSERT_TRUE(session.open());

    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "temporary NACK"));
    transport.send_actions.push_back(SessionStatus::success());
    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x01, 0x80, {0x11, 0x22}}});

    RawFrame reply;
    const SessionStatus status = session.query_read(0x08u, 0x80u, reply);
    ASSERT_TRUE(status);
    EXPECT_EQ(status.attempts, 2);
    ASSERT_EQ(transport.send_calls, 2);
    ASSERT_EQ(transport.read_calls, 1);
    ASSERT_EQ(transport.delays.size(), 1U);
    EXPECT_EQ(transport.delays[0], 15000U);
    ASSERT_EQ(transport.sent_frames.size(), 2U);
    EXPECT_EQ(transport.sent_frames[0].type_id, 0U);
    EXPECT_EQ(transport.sent_frames[0].opcode, kSetReplyOpcode);
    ASSERT_EQ(transport.sent_frames[0].payload.size(), 1U);
    EXPECT_EQ(transport.sent_frames[0].payload[0], 0x80U);
    EXPECT_EQ(reply.type_id, 0x01U);
    EXPECT_EQ(reply.opcode, 0x80U);
    ASSERT_EQ(reply.payload.size(), 2U);
    EXPECT_EQ(reply.payload[0], 0x11U);
}

TEST(CrumbsSessionTest, QueryReadStopsOnNonRetryableFailure) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 3});
    ASSERT_TRUE(session.open());

    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::InvalidArgument, "bad frame"));

    RawFrame reply;
    const SessionStatus status = session.query_read(0x08u, 0x80u, reply);
    EXPECT_FALSE(status);
    EXPECT_EQ(status.code, SessionErrorCode::InvalidArgument);
    EXPECT_EQ(status.attempts, 1);
    EXPECT_EQ(transport.send_calls, 1);
    EXPECT_TRUE(transport.delays.empty());
    EXPECT_EQ(transport.read_calls, 0);
}

TEST(CrumbsSessionTest, QueryReadDoesNotRetryABusTimeout) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 3});
    ASSERT_TRUE(session.open());

    // The kernel adapter's ETIMEDOUT: the bus is down, and each write blocks
    // about 1 s before failing (#166).
    for (int i = 0; i < 4; ++i) {
        transport.send_actions.push_back(
            SessionStatus::failure(SessionErrorCode::WriteFailed, "Connection timed out", ETIMEDOUT));
    }

    RawFrame reply;
    const SessionStatus status = session.query_read(0x08u, 0x80u, reply);
    EXPECT_FALSE(status);
    EXPECT_EQ(status.code, SessionErrorCode::WriteFailed);
    EXPECT_EQ(status.native_code, ETIMEDOUT);
    EXPECT_EQ(status.attempts, 1);
    EXPECT_EQ(transport.send_calls, 1);
    EXPECT_EQ(transport.read_calls, 0);
}

TEST(CrumbsSessionTest, OtherWriteFailuresStillRetryToRetryCount) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 3});
    ASSERT_TRUE(session.open());

    for (int i = 0; i < 4; ++i) {
        transport.send_actions.push_back(
            SessionStatus::failure(SessionErrorCode::WriteFailed, "Input/output error", EIO));
    }

    RawFrame reply;
    const SessionStatus status = session.query_read(0x08u, 0x80u, reply);
    EXPECT_FALSE(status);
    EXPECT_EQ(status.native_code, EIO);
    EXPECT_EQ(status.attempts, 4);
    EXPECT_EQ(transport.send_calls, 4);
}

TEST(CrumbsSessionTest, ScanRequiresOpenAndReturnsResults) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 1});

    std::vector<ScanResult> results;
    SessionStatus status = session.scan(ScanOptions{}, results);
    EXPECT_FALSE(status);
    EXPECT_EQ(status.code, SessionErrorCode::NotOpen);

    ASSERT_TRUE(session.open());
    transport.scan_results = {
        ScanResult{0x08u, true, 0x01u},
        ScanResult{0x09u, true, 0x02u},
    };

    status = session.scan(ScanOptions{}, results);
    ASSERT_TRUE(status);
    ASSERT_EQ(results.size(), 2U);
    EXPECT_EQ(results[0].address, 0x08U);
    EXPECT_EQ(results[0].type_id, 0x01U);
    EXPECT_EQ(results[1].address, 0x09U);
    EXPECT_EQ(results[1].type_id, 0x02U);
}

TEST(CrumbsSessionTest, RejectsOversizedPayloadBeforeTransportCall) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 1});
    ASSERT_TRUE(session.open());

    RawFrame frame;
    frame.type_id = 0x01u;
    frame.opcode = 0x02u;
    frame.payload.resize(kMaxPayloadBytes + 1u, 0xAAu);

    const SessionStatus status = session.send(0x08u, frame);
    EXPECT_FALSE(status);
    EXPECT_EQ(status.code, SessionErrorCode::InvalidArgument);
    EXPECT_EQ(transport.send_calls, 0);
}

// ---------------------------------------------------------------------------
// Per-address I/O statistics (#87) — the counters behind DeviceHealth.
// ---------------------------------------------------------------------------

TEST(CrumbsSessionStats, SuccessSetsLastSeenAndCountsOk) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 2});
    ASSERT_TRUE(session.open());

    // Never-contacted address starts zeroed with no last_success.
    AddressStats before = session.stats_for(0x08u);
    EXPECT_EQ(before.ok, 0U);
    EXPECT_FALSE(before.has_success);

    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x01, 0x80, {0x11}}});
    RawFrame reply;
    ASSERT_TRUE(session.query_read(0x08u, 0x80u, reply));

    const AddressStats after = session.stats_for(0x08u);
    EXPECT_EQ(after.ok, 1U);
    EXPECT_EQ(after.failed, 0U);
    EXPECT_EQ(after.retried_attempts, 0U);
    EXPECT_TRUE(after.has_success);
    EXPECT_GT(after.last_success.time_since_epoch().count(), 0);
}

TEST(CrumbsSessionStats, MaskedRetryStaysVisibleInRetriedAttempts) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 2});
    ASSERT_TRUE(session.open());

    // Attempt 1 fails on the wire, attempt 2 succeeds — the operation reports
    // success, but the flakiness must not vanish from the stats.
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "temporary NACK"));
    transport.send_actions.push_back(SessionStatus::success());
    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x01, 0x80, {0x11}}});

    RawFrame reply;
    ASSERT_TRUE(session.query_read(0x08u, 0x80u, reply));

    const AddressStats stats = session.stats_for(0x08u);
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.failed, 0U);
    EXPECT_EQ(stats.retried_attempts, 1U);
    EXPECT_TRUE(stats.has_success);
}

TEST(CrumbsSessionStats, RejectionCountsBesideOkNotInsteadOfIt) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 2});
    ASSERT_TRUE(session.open());

    // The transport delivered a frame (io_ok); the adapter then found it was
    // not the reply it asked for. Both facts must survive: the I/O worked, the
    // reply was useless. Folding the second into `failed` would erase the
    // difference between "bus did not answer" and "bus answered wrong", which
    // is the distinction the runtime's device-loss classification rests on
    // (anolis-provider-bread#129).
    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x01, 0x80, {0x11}}});
    RawFrame reply;
    ASSERT_TRUE(session.query_read(0x08u, 0x80u, reply));
    session.record_rejection(0x08u);

    const AddressStats stats = session.stats_for(0x08u);
    EXPECT_EQ(stats.ok, 1U);
    EXPECT_EQ(stats.failed, 0U);
    EXPECT_EQ(stats.rejected, 1U);
    EXPECT_TRUE(stats.has_success);

    // Never-contacted address: zero, not garbage.
    EXPECT_EQ(session.stats_for(0x09u).rejected, 0U);
}

TEST(CrumbsSessionStats, ExhaustedRetriesCountOneFailure) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 1});
    ASSERT_TRUE(session.open());

    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));

    RawFrame frame{0x01, 0x02, {0xAA}};
    EXPECT_FALSE(session.send(0x08u, frame));

    const AddressStats stats = session.stats_for(0x08u);
    EXPECT_EQ(stats.ok, 0U);
    EXPECT_EQ(stats.failed, 1U);
    EXPECT_EQ(stats.retried_attempts, 1U);
    EXPECT_FALSE(stats.has_success);
}

TEST(CrumbsSessionStats, ValidationFailuresAreNotIo) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 1});
    ASSERT_TRUE(session.open());

    RawFrame oversized;
    oversized.payload.resize(kMaxPayloadBytes + 1u, 0xAAu);
    EXPECT_FALSE(session.send(0x08u, oversized));

    const AddressStats stats = session.stats_for(0x08u);
    EXPECT_EQ(stats.ok, 0U);
    EXPECT_EQ(stats.failed, 0U);
}

TEST(CrumbsSessionStats, StatsAreTrackedPerAddress) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 1});
    ASSERT_TRUE(session.open());

    RawFrame frame{0x01, 0x02, {0xAA}};
    ASSERT_TRUE(session.send(0x08u, frame));
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    EXPECT_FALSE(session.send(0x09u, frame));

    EXPECT_EQ(session.stats_for(0x08u).ok, 1U);
    EXPECT_EQ(session.stats_for(0x08u).failed, 0U);
    EXPECT_EQ(session.stats_for(0x09u).ok, 0U);
    EXPECT_EQ(session.stats_for(0x09u).failed, 1U);
}

// #265: a side query's failure is counted, but it neither marks the address
// failed nor, with the next success, arms a recovery; a primary one does.
TEST(CrumbsSessionRecovery, ASideQueryFailureArmsNoRecovery) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());
    RawFrame frame{0x01, 0x02, {0xAA}};
    RawFrame reply;

    transport.read_actions.push_back({SessionStatus::failure(SessionErrorCode::ReadFailed, "no reply"), {}});
    EXPECT_FALSE(session.query_read_side(0x14u, 0x7Au, reply));
    EXPECT_EQ(session.stats_for(0x14u).failed, 1U);
    EXPECT_FALSE(session.last_op_failed(0x14u));
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_FALSE(session.recovery_pending(0x14u));
    EXPECT_FALSE(session.take_recovery(0x14u));

    // The same failure as a primary query does.
    transport.read_actions.push_back({SessionStatus::failure(SessionErrorCode::ReadFailed, "no reply"), {}});
    EXPECT_FALSE(session.query_read(0x14u, 0x80u, reply));
    EXPECT_TRUE(session.last_op_failed(0x14u));
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_TRUE(session.recovery_pending(0x14u));
    EXPECT_TRUE(session.take_recovery(0x14u));

    // A side success does not end an outage either.
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    EXPECT_FALSE(session.send(0x14u, frame));
    const uint64_t ok_before = session.stats_for(0x14u).ok;
    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x01, 0x7A, {0x00}}});
    ASSERT_TRUE(session.query_read_side(0x14u, 0x7Au, reply));
    EXPECT_TRUE(session.last_op_failed(0x14u));
    EXPECT_FALSE(session.recovery_pending(0x14u));
    EXPECT_EQ(session.stats_for(0x14u).ok, ok_before + 1) << "a side success counts in the stats";
}

// A reply that arrives but fails its CRC came from a device that is there
// (feastorg/Slice_DCMT#119: 3-9 % of GET_STATE CRCs while the motor loop
// runs). It is retried, and even when every attempt fails it is counted and
// the read fails, but it is not an outage: no mark, no recovery. A read that
// gets no reply is.
TEST(CrumbsSessionRecovery, ACrcFailureIsNotAnOutage) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 2});
    ASSERT_TRUE(session.open());
    RawFrame frame{0x01, 0x02, {0xAA}};
    RawFrame reply;
    const auto crc = SessionStatus::failure(SessionErrorCode::DecodeFailed, "CRC mismatch");

    for (int attempt = 0; attempt < 3; ++attempt) {
        transport.read_actions.push_back({crc, {}});
    }
    const SessionStatus corrupted = session.query_read(0x14u, 0x80u, reply);
    EXPECT_FALSE(corrupted);
    EXPECT_EQ(corrupted.code, SessionErrorCode::DecodeFailed);
    EXPECT_EQ(corrupted.attempts, 3);
    EXPECT_EQ(session.stats_for(0x14u).failed, 1U);
    EXPECT_FALSE(session.last_op_failed(0x14u)) << "a corrupted reply marked an outage";
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_FALSE(session.recovery_pending(0x14u));

    // A CRC failure that then succeeds on a retry is a plain success.
    transport.read_actions.push_back({crc, {}});
    transport.read_actions.push_back({SessionStatus::success(), RawFrame{0x02, 0x80, {0x00}}});
    ASSERT_TRUE(session.query_read(0x14u, 0x80u, reply));
    EXPECT_FALSE(session.recovery_pending(0x14u));

    // No reply at all is an outage, as before.
    for (int attempt = 0; attempt < 3; ++attempt) {
        transport.read_actions.push_back({SessionStatus::failure(SessionErrorCode::ReadFailed, "NACK"), {}});
    }
    EXPECT_FALSE(session.query_read(0x14u, 0x80u, reply));
    EXPECT_TRUE(session.last_op_failed(0x14u));
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_TRUE(session.take_recovery(0x14u));

    // After a real outage a CRC failure neither clears the mark nor ends the
    // outage: the recovery waits for a clean exchange (a rebooted board's).
    for (int attempt = 0; attempt < 3; ++attempt) {
        transport.read_actions.push_back({SessionStatus::failure(SessionErrorCode::ReadFailed, "NACK"), {}});
    }
    EXPECT_FALSE(session.query_read(0x14u, 0x80u, reply));
    for (int attempt = 0; attempt < 3; ++attempt) {
        transport.read_actions.push_back({crc, {}});
    }
    EXPECT_FALSE(session.query_read(0x14u, 0x80u, reply));
    EXPECT_TRUE(session.last_op_failed(0x14u)) << "a corrupted reply cleared the outage";
    EXPECT_FALSE(session.recovery_pending(0x14u)) << "a corrupted reply ended the outage";
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_TRUE(session.take_recovery(0x14u));
}

TEST(CrumbsSessionRecovery, SuccessAfterFailureSetsRecoveryOnce) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    RawFrame frame{0x01, 0x02, {0xAA}};

    // Success with no prior failure is not a recovery.
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_FALSE(session.take_recovery(0x14u));

    // Two consecutive failures then a success -> exactly one recovery.
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    EXPECT_FALSE(session.send(0x14u, frame));
    EXPECT_FALSE(session.send(0x14u, frame));
    EXPECT_FALSE(session.take_recovery(0x14u));

    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_TRUE(session.take_recovery(0x14u));
    EXPECT_FALSE(session.take_recovery(0x14u));

    // Further successes do not re-flag.
    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_FALSE(session.take_recovery(0x14u));
}

TEST(CrumbsSessionRecovery, RecoveryIsTrackedPerAddress) {
    FakeTransport transport;
    Session session(transport, SessionOptions{"/dev/i2c-1", 10000u, 100u, 0});
    ASSERT_TRUE(session.open());

    RawFrame frame{0x01, 0x02, {0xAA}};
    transport.send_actions.push_back(SessionStatus::failure(SessionErrorCode::WriteFailed, "NACK"));
    EXPECT_FALSE(session.send(0x14u, frame));
    ASSERT_TRUE(session.send(0x15u, frame));

    EXPECT_FALSE(session.take_recovery(0x15u));

    ASSERT_TRUE(session.send(0x14u, frame));
    EXPECT_TRUE(session.take_recovery(0x14u));
}

}  // namespace
}  // namespace anolis_provider_bread::crumbs