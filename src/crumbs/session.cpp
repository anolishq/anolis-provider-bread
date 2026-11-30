/**
 * @file session.cpp
 * @brief Serialized CRUMBS session logic layered on top of the transport
 * backend.
 *
 * `Session` centralizes validation, retry policy, and request serialization so
 * higher layers can treat CRUMBS bus access as one synchronized resource.
 */

#include "crumbs/session.hpp"

#include <algorithm>
#include <cerrno>
#include <optional>
#include <sstream>
#include <utility>

#include "config/provider_config.hpp"
#include "logging/logger.hpp"

namespace anolis_provider_bread::crumbs {
namespace {

std::string describe_address(const std::optional<uint8_t> &address) {
    if (!address.has_value()) {
        return {};
    }
    return " addr=" + format_i2c_address(static_cast<int>(*address));
}

std::string describe_failure(const std::string &operation, const SessionStatus &status,
                             const std::optional<uint8_t> &address) {
    std::ostringstream out;
    out << operation << " failed" << describe_address(address) << " code=" << to_string(status.code)
        << " attempts=" << status.attempts;
    if (status.native_code != 0) {
        out << " native_code=" << status.native_code;
    }
    if (!status.message.empty()) {
        out << " message=\"" << status.message << '\"';
    }
    return out.str();
}

template <typename Fn>
SessionStatus execute_with_retry(const SessionOptions &options, const std::string &operation,
                                 const std::optional<uint8_t> &address, Fn &&fn) {
    const int max_attempts = std::max(1, options.retry_count + 1);
    SessionStatus last = SessionStatus::failure(SessionErrorCode::TransportError, operation + " did not run");

    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        last = fn();
        last.attempts = attempt;
        if (last) {
            return last;
        }

        // Retries are limited to transport-style failures; argument and state
        // validation errors return immediately without reissuing bus traffic.
        // ETIMEDOUT is the kernel adapter giving up on a bus that is down: each
        // attempt blocks about 1 s, so retrying only multiplies the stall (#166).
        if (!is_retryable(last.code) || last.native_code == ETIMEDOUT || attempt == max_attempts) {
            logging::error(describe_failure(operation, last, address));
            return last;
        }

        logging::warning(describe_failure(operation, last, address) + " retrying");
    }

    return last;
}

}  // namespace

Session::Session(Transport &transport, SessionOptions options) : transport_(transport), options_(std::move(options)) {}

const SessionOptions &Session::options() const { return options_; }

bool Session::is_open() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return transport_.is_open();
}

SessionStatus Session::open() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (transport_.is_open()) {
        return SessionStatus::failure(SessionErrorCode::AlreadyOpen, "CRUMBS session is already open");
    }

    SessionStatus validation = validate_open_options();
    if (!validation) {
        return validation;
    }

    SessionStatus status = transport_.open(options_);
    status.attempts = 1;
    if (status) {
        logging::info("opened CRUMBS session on bus " + options_.bus_path);
        return status;
    }

    logging::error(describe_failure("open", status, std::nullopt));
    return status;
}

void Session::close() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    transport_.close();
}

SessionStatus Session::scan(const ScanOptions &options, std::vector<ScanResult> &out) {
    std::lock_guard<std::mutex> lock(mutex_);

    SessionStatus validation = validate_scan_options(options);
    if (!validation) {
        return validation;
    }
    if (!transport_.is_open()) {
        return SessionStatus::failure(SessionErrorCode::NotOpen, "CRUMBS session is not open");
    }

    out.clear();
    return execute_with_retry(options_, "scan", std::nullopt, [&]() { return transport_.scan(options, out); });
}

SessionStatus Session::send(uint8_t address, const RawFrame &frame) {
    std::lock_guard<std::mutex> lock(mutex_);

    SessionStatus address_status = validate_address(address);
    if (!address_status) {
        return address_status;
    }
    SessionStatus frame_status = validate_frame(frame);
    if (!frame_status) {
        return frame_status;
    }
    if (!transport_.is_open()) {
        return SessionStatus::failure(SessionErrorCode::NotOpen, "CRUMBS session is not open");
    }

    SessionStatus status =
        execute_with_retry(options_, "send", address, [&]() { return transport_.send(address, frame); });
    record_outcome(address, status);
    return status;
}

SessionStatus Session::read(uint8_t address, RawFrame &frame) {
    std::lock_guard<std::mutex> lock(mutex_);

    SessionStatus address_status = validate_address(address);
    if (!address_status) {
        return address_status;
    }
    if (!transport_.is_open()) {
        return SessionStatus::failure(SessionErrorCode::NotOpen, "CRUMBS session is not open");
    }

    const uint32_t timeout_us = options_.timeout_ms > (UINT32_MAX / 1000u) ? UINT32_MAX : options_.timeout_ms * 1000u;

    SessionStatus status =
        execute_with_retry(options_, "read", address, [&]() { return transport_.read(address, frame, timeout_us); });
    record_outcome(address, status);
    return status;
}

SessionStatus Session::query_read(uint8_t address, uint8_t reply_opcode, RawFrame &out) {
    return query_read_impl(address, reply_opcode, out, false);
}

SessionStatus Session::query_read_side(uint8_t address, uint8_t reply_opcode, RawFrame &out) {
    return query_read_impl(address, reply_opcode, out, true);
}

SessionStatus Session::query_read_impl(uint8_t address, uint8_t reply_opcode, RawFrame &out, bool side) {
    std::lock_guard<std::mutex> lock(mutex_);

    SessionStatus address_status = validate_address(address);
    if (!address_status) {
        return address_status;
    }
    if (!transport_.is_open()) {
        return SessionStatus::failure(SessionErrorCode::NotOpen, "CRUMBS session is not open");
    }

    RawFrame query;
    query.type_id = 0u;
    query.opcode = kSetReplyOpcode;
    query.payload.push_back(reply_opcode);

    const uint32_t timeout_us = options_.timeout_ms > (UINT32_MAX / 1000u) ? UINT32_MAX : options_.timeout_ms * 1000u;

    // Hold the session lock across send → delay → read so the SET_REPLY query
    // sequence cannot interleave with another caller on the shared bus.
    SessionStatus status = execute_with_retry(options_, "query_read", address, [&]() {
        SessionStatus attempt = transport_.send(address, query);
        if (!attempt) {
            return attempt;
        }

        transport_.delay_us(options_.query_delay_us);
        return transport_.read(address, out, timeout_us);
    });
    record_outcome(address, status, side);
    return status;
}

AddressStats Session::stats_for(uint8_t address) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = stats_.find(address);
    return it == stats_.end() ? AddressStats{} : it->second;
}

void Session::record_rejection(uint8_t address) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stats_[address].rejected;
}

void Session::record_outcome(uint8_t address, const SessionStatus &status, bool side) {
    AddressStats &stats = stats_[address];
    if (status.attempts > 1) {
        stats.retried_attempts += static_cast<uint64_t>(status.attempts - 1);
    }
    if (status.ok()) {
        ++stats.ok;
        stats.has_success = true;
        stats.last_success = std::chrono::system_clock::now();
        if (side) {
            return;  // a side query neither ends an outage nor starts one
        }
        // A success directly after one or more failures marks the address as
        // recovered (e.g. back from an e-stop power cut). Consumers pick this
        // up via take_recovery() to re-apply per-device session state such as
        // the firmware command watchdog, which a reboot resets.
        if (last_op_failed_.count(address) != 0) {
            last_op_failed_.erase(address);
            recovery_pending_.insert(address);
        }
    } else {
        ++stats.failed;
        // A reply that arrived but failed its CRC (the transport's
        // DecodeFailed) came from a device that is there: Slice_DCMT fails
        // 3-9 % of GET_STATE CRCs while its motor loop runs
        // (feastorg/Slice_DCMT#119). Even after every retry it is not an
        // outage, so it neither marks the address nor, with the next success,
        // arms a recovery that would re-drive the safe outputs mid-run.
        // Only the last attempt's code counts: NACKs followed by a corrupted
        // reply mean the device is answering again.
        const bool delivered = status.code == SessionErrorCode::DecodeFailed;
        if (!side && !delivered) {
            last_op_failed_.insert(address);
        }
    }
}

bool Session::recovery_pending(uint8_t address) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return recovery_pending_.count(address) != 0;
}

bool Session::take_recovery(uint8_t address) {
    std::lock_guard<std::mutex> lock(mutex_);
    return recovery_pending_.erase(address) != 0;
}

bool Session::last_op_failed(uint8_t address) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_op_failed_.count(address) != 0;
}

SessionStatus Session::validate_open_options() const {
    if (options_.bus_path.empty()) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "session bus_path must not be empty");
    }
    if (options_.retry_count < 0) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "session retry_count must be non-negative");
    }
    return SessionStatus::success();
}

SessionStatus Session::validate_scan_options(const ScanOptions &options) const {
    if (options.start_address < kMinI2cAddress || options.start_address > kMaxI2cAddress) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument,
                                      "scan start_address is outside the supported I2C range");
    }
    if (options.end_address < kMinI2cAddress || options.end_address > kMaxI2cAddress) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument,
                                      "scan end_address is outside the supported I2C range");
    }
    if (options.start_address > options.end_address) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "scan start_address must be <= end_address");
    }
    if (options.max_results == 0u) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "scan max_results must be greater than zero");
    }
    return SessionStatus::success();
}

SessionStatus Session::validate_address(uint8_t address) const {
    if (address < kMinI2cAddress || address > kMaxI2cAddress) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "I2C address is outside the supported range");
    }
    return SessionStatus::success();
}

SessionStatus Session::validate_frame(const RawFrame &frame) const {
    if (frame.payload.size() > kMaxPayloadBytes) {
        return SessionStatus::failure(SessionErrorCode::InvalidArgument, "CRUMBS payload exceeds 27 byte maximum");
    }
    return SessionStatus::success();
}

SessionOptions make_session_options(const ProviderConfig &config) {
    SessionOptions options;
    options.bus_path = config.bus_path;
    options.query_delay_us = static_cast<uint32_t>(config.query_delay_us);
    options.timeout_ms = static_cast<uint32_t>(config.timeout_ms);
    options.retry_count = config.retry_count;
    return options;
}

bool is_retryable(SessionErrorCode code) {
    switch (code) {
        case SessionErrorCode::ScanFailed:
        case SessionErrorCode::WriteFailed:
        case SessionErrorCode::ReadFailed:
        case SessionErrorCode::Timeout:
        case SessionErrorCode::DecodeFailed:
        case SessionErrorCode::TransportError:
            return true;
        case SessionErrorCode::Ok:
        case SessionErrorCode::InvalidArgument:
        case SessionErrorCode::NotOpen:
        case SessionErrorCode::AlreadyOpen:
        case SessionErrorCode::OpenFailed:
            return false;
    }

    return false;
}

std::string to_string(SessionErrorCode code) {
    switch (code) {
        case SessionErrorCode::Ok:
            return "ok";
        case SessionErrorCode::InvalidArgument:
            return "invalid_argument";
        case SessionErrorCode::NotOpen:
            return "not_open";
        case SessionErrorCode::AlreadyOpen:
            return "already_open";
        case SessionErrorCode::OpenFailed:
            return "open_failed";
        case SessionErrorCode::ScanFailed:
            return "scan_failed";
        case SessionErrorCode::WriteFailed:
            return "write_failed";
        case SessionErrorCode::ReadFailed:
            return "read_failed";
        case SessionErrorCode::Timeout:
            return "timeout";
        case SessionErrorCode::DecodeFailed:
            return "decode_failed";
        case SessionErrorCode::TransportError:
            return "transport_error";
    }

    return "unknown";
}

}  // namespace anolis_provider_bread::crumbs
