#pragma once

/**
 * @file session.hpp
 * @brief Serialized CRUMBS session and transport contracts for the BREAD
 * provider.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "config/provider_config.hpp"

namespace anolis_provider_bread::crumbs {

constexpr uint8_t kSetReplyOpcode = 0xFE;
constexpr std::size_t kMaxPayloadBytes = 27u;
constexpr uint8_t kMinI2cAddress = 0x08u;
constexpr uint8_t kMaxI2cAddress = 0x77u;
constexpr std::size_t kDefaultMaxScanResults = 32u;

/**
 * @brief Provider-local error codes for CRUMBS session operations.
 */
enum class SessionErrorCode {
    Ok,
    InvalidArgument,
    NotOpen,
    AlreadyOpen,
    OpenFailed,
    ScanFailed,
    WriteFailed,
    ReadFailed,
    Timeout,
    DecodeFailed,
    TransportError,
};

/**
 * @brief Lightweight status object returned by CRUMBS transport/session APIs.
 */
struct SessionStatus {
    SessionErrorCode code = SessionErrorCode::Ok;
    std::string message;
    int native_code = 0;
    int attempts = 0;

    /** @brief Report whether the status represents success. */
    bool ok() const { return code == SessionErrorCode::Ok; }

    /** @brief Allow status objects to be used directly in boolean checks. */
    explicit operator bool() const { return ok(); }

    /** @brief Construct the canonical success status. */
    static SessionStatus success() { return {}; }

    /** @brief Construct a failure status with optional native transport details.
     */
    static SessionStatus failure(SessionErrorCode code_in, std::string message_in, int native_code_in = 0,
                                 int attempts_in = 0) {
        SessionStatus status;
        status.code = code_in;
        status.message = std::move(message_in);
        status.native_code = native_code_in;
        status.attempts = attempts_in;
        return status;
    }
};

/**
 * @brief Raw CRUMBS frame used by the transport layer.
 */
struct RawFrame {
    uint8_t type_id = 0;
    uint8_t opcode = 0;
    std::vector<uint8_t> payload;
};

/**
 * @brief One discovered address returned from a CRUMBS bus scan.
 */
struct ScanResult {
    uint8_t address = 0;
    bool has_type_id = false;
    uint8_t type_id = 0;
};

/**
 * @brief Cumulative per-address I/O statistics kept by `Session`.
 *
 * Counters are attempt-aware: `retried_attempts` counts every attempt beyond
 * an operation's first, so failures that a later retry masks stay visible in
 * health output instead of disappearing into a success. Only operations that
 * reached the transport are counted; argument/state validation failures are
 * not I/O.
 */
struct AddressStats {
    uint64_t ok = 0;
    uint64_t failed = 0;
    uint64_t retried_attempts = 0;
    /** @brief Replies the transport delivered intact but the adapter could not
     * use: wrong type/opcode for the request, or a payload it could not parse.
     * Counted separately from `failed` on purpose -- "the bus did not answer"
     * and "the bus answered with the wrong frame" are different faults, and
     * the runtime's device-loss classification depends on telling them apart
     * (anolis-provider-bread#129). */
    uint64_t rejected = 0;
    bool has_success = false;
    /** @brief Wall-clock time of the last successful operation; meaningful only
     * when `has_success` is true. */
    std::chrono::system_clock::time_point last_success{};
};

/**
 * @brief Session-level transport options derived from provider config.
 */
struct SessionOptions {
    std::string bus_path;
    uint32_t query_delay_us = 10000u;
    uint32_t timeout_ms = 100u;
    int retry_count = 2;
};

/**
 * @brief Options controlling a CRUMBS scan operation.
 */
struct ScanOptions {
    uint8_t start_address = kMinI2cAddress;
    uint8_t end_address = kMaxI2cAddress;
    bool strict = false;
    std::size_t max_results = kDefaultMaxScanResults;
};

/**
 * @brief Abstract transport backend used by `Session`.
 *
 * Implementations own the platform-specific bus mechanics; `Session` layers
 * validation, retry, delay, and serialized access on top.
 */
class Transport {
public:
    virtual ~Transport() = default;

    /** @brief Open the transport using the provided session options. */
    virtual SessionStatus open(const SessionOptions &options) = 0;

    /** @brief Close the transport and release underlying resources. */
    virtual void close() noexcept = 0;

    /** @brief Report whether the transport is currently open. */
    virtual bool is_open() const = 0;

    /** @brief Scan the configured bus range for CRUMBS responders. */
    virtual SessionStatus scan(const ScanOptions &options, std::vector<ScanResult> &out) = 0;

    /** @brief Send one raw frame to a device address. */
    virtual SessionStatus send(uint8_t address, const RawFrame &frame) = 0;

    /** @brief Read one raw frame from a device address with a timeout. */
    virtual SessionStatus read(uint8_t address, RawFrame &frame, uint32_t timeout_us) = 0;

    /** @brief Sleep for a transport-appropriate delay between request phases. */
    virtual void delay_us(uint32_t delay_us) = 0;
};

/**
 * @brief Serialized CRUMBS session facade used by startup and device adapters.
 *
 * Threading:
 * All public operations take an internal mutex so scan/send/read/query
 * sequences do not interleave on the shared transport.
 *
 * Error handling:
 * Retry behavior is driven by `SessionOptions::retry_count`. Per-operation
 * failures are returned as `SessionStatus` rather than thrown.
 */
class Session {
public:
    Session(Transport &transport, SessionOptions options);

    /** @brief Return the immutable options used by this session. */
    const SessionOptions &options() const;

    /** @brief Report whether the underlying transport is open. */
    bool is_open() const;

    /** @brief Open the underlying transport after validating session options. */
    SessionStatus open();

    /** @brief Close the underlying transport. */
    void close() noexcept;

    /** @brief Scan the configured bus range for CRUMBS responders. */
    SessionStatus scan(const ScanOptions &options, std::vector<ScanResult> &out);

    /** @brief Send one CRUMBS frame to a device address. */
    SessionStatus send(uint8_t address, const RawFrame &frame);

    /** @brief Read one CRUMBS frame from a device address. */
    SessionStatus read(uint8_t address, RawFrame &frame);

    /**
     * @brief Execute the CRUMBS SET_REPLY query-read sequence.
     *
     * This sends the `kSetReplyOpcode` request, waits `query_delay_us`, and
     * then reads the reply frame under one session lock.
     */
    SessionStatus query_read(uint8_t address, uint8_t reply_opcode, RawFrame &out);

    /**
     * @brief query_read() for a side query: one sent after a successful read
     * of the same device, such as GET_FAULTS or GET_INPUTS beside GET_STATE.
     *
     * Its outcome counts in the stats, but it neither marks the address
     * failed nor arms a recovery: the device has just answered, so a failure
     * here is not an outage, and a recovery would re-drive its safe outputs
     * mid-run (anolis-provider-bread#265). A device that is really gone fails
     * its primary read too.
     */
    SessionStatus query_read_side(uint8_t address, uint8_t reply_opcode, RawFrame &out);

    /**
     * @brief Whether a recovery is pending for one address, without consuming it.
     */
    bool recovery_pending(uint8_t address) const;

    /**
     * @brief Return a copy of the cumulative I/O statistics for one address.
     *
     * Feeds per-device health (`DeviceHealth.last_seen` and the io_* metrics,
     * anolis-provider-bread#87). Returns zeroed stats for an address this
     * session has never performed I/O against.
     */
    AddressStats stats_for(uint8_t address) const;

    /**
     * @brief Consume the recovery flag for one address.
     *
     * The flag is set when an operation succeeds directly after one or more
     * failures (the address came back — e.g. after an e-stop power cut).
     * Returns true at most once per recovery; callers use it to re-apply
     * per-device session state that a device reboot resets (such as the
     * firmware command watchdog, anolis-provider-bread#112).
     */
    bool take_recovery(uint8_t address);

    /**
     * @brief Report whether the most recent operation against one address
     * failed.
     *
     * Cleared by the next successful operation. Lets callers skip optional bus
     * I/O, such as the health read's watchdog query, against a device already
     * known to be unreachable (anolis-provider-bread#166).
     */
    bool last_op_failed(uint8_t address) const;

    /**
     * @brief Record a reply the adapter rejected after a successful read.
     *
     * The session counted the I/O as `ok` -- a CRC-valid frame came back --
     * but it was not the reply the adapter asked for. Without this the health
     * surface reports a clean device while the runtime sees every one of its
     * reads fail (anolis-provider-bread#129).
     */
    void record_rejection(uint8_t address);

private:
    SessionStatus validate_open_options() const;
    SessionStatus validate_scan_options(const ScanOptions &options) const;
    SessionStatus validate_address(uint8_t address) const;
    SessionStatus validate_frame(const RawFrame &frame) const;

    /** @brief Record one completed transport operation. Caller must hold
     * `mutex_`. */
    void record_outcome(uint8_t address, const SessionStatus &status, bool side = false);

    SessionStatus query_read_impl(uint8_t address, uint8_t reply_opcode, RawFrame &out, bool side);

    Transport &transport_;
    SessionOptions options_;
    mutable std::mutex mutex_;
    std::map<uint8_t, AddressStats> stats_;
    // Addresses whose most recent operation failed / that have an unconsumed
    // failure->success transition. Guarded by mutex_.
    std::set<uint8_t> last_op_failed_;
    std::set<uint8_t> recovery_pending_;
};

/** @brief Build session transport options from resolved provider config. */
SessionOptions make_session_options(const ProviderConfig &config);

/** @brief Report whether a session error is eligible for retry. */
bool is_retryable(SessionErrorCode code);

/** @brief Convert a session error code to a stable debug string. */
std::string to_string(SessionErrorCode code);

}  // namespace anolis_provider_bread::crumbs
