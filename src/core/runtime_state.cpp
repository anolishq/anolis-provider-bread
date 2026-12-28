/**
 * @file runtime_state.cpp
 * @brief Process-wide runtime state ownership for the BREAD provider.
 *
 * This module owns the startup snapshot plus the optional live CRUMBS session.
 * Successful reinitialization swaps the new session and snapshot in together so
 * handlers never observe a mismatched inventory/session pair.
 */

#include "core/runtime_state.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "anolis/provider_sdk/i2c/fault_injecting_i2c_bus.hpp"
#include "anolis/provider_sdk/i2c/i2c_bus.hpp"
#include "core/host_check.hpp"
#include "core/startup.hpp"
#include "crumbs/crumbs_canned_bus.hpp"
#include "crumbs/crumbs_transport.hpp"
#include "crumbs/session.hpp"
#include "devices/common/bread_compatibility.hpp"
#include "devices/common/safe_outputs.hpp"
#include "devices/common/watchdog.hpp"
#include "devices/common/watchdog_keepalive.hpp"
#include "devices/dcmt/dcmt_adapter.hpp"
#include "logging/logger.hpp"

namespace anolis_provider_bread::runtime {
namespace {

std::mutex g_mutex;
RuntimeState g_state;

// Session ownership: transport must outlive session (declared first, destroyed
// last).
std::unique_ptr<crumbs::Transport> g_transport;
std::unique_ptr<crumbs::Session> g_session;
// Feeds g_session's armed watchdogs until the runtime's first call (#190).
// Stopped before the session it uses is destroyed.
std::unique_ptr<watchdog::Keepalive> g_keepalive;

bool is_mock_mode(const ProviderConfig &config) { return config.bus_path.rfind("mock://", 0) == 0; }

std::string build_startup_message(int device_count, int unsupported_count, const std::vector<std::string> &missing_ids,
                                  const std::string &inventory_mode) {
    std::ostringstream msg;
    msg << "BREAD discovery complete (" << inventory_mode << "): " << device_count << " device(s) active";
    if (unsupported_count > 0) {
        msg << ", " << unsupported_count << " unsupported";
    }
    if (!missing_ids.empty()) {
        msg << ", " << missing_ids.size() << " expected device(s) missing";
    }
    return msg.str();
}

// Publish a started-but-not-ready snapshot: no devices and no session, every
// configured device reported missing with the reason, so health shows why.
void publish_not_ready(RuntimeState state, const std::string &reason) {
    state.ready = false;
    state.startup_message = reason;
    state.inventory_mode = "unavailable";
    for (const auto &spec : state.config.devices) {
        state.missing_expected_ids.push_back(spec.id);
        state.missing_expected_details[spec.id] = reason;
    }
    logging::error(reason);

    std::unique_ptr<crumbs::Session> old_session;
    std::unique_ptr<crumbs::Transport> old_transport;
    std::unique_ptr<watchdog::Keepalive> old_keepalive;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = std::move(state);
        old_keepalive = std::move(g_keepalive);
        old_session = std::move(g_session);
        old_transport = std::move(g_transport);
    }
    old_keepalive.reset();
}

}  // namespace

void reset() {
    dcmt::forget_setpoints();
    // Destroy session before transport, and do it outside the lock so teardown
    // does not block unrelated snapshot readers longer than necessary.
    std::unique_ptr<crumbs::Session> old_session;
    std::unique_ptr<crumbs::Transport> old_transport;
    std::unique_ptr<watchdog::Keepalive> old_keepalive;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = RuntimeState{};
        old_keepalive = std::move(g_keepalive);
        old_session = std::move(g_session);
        old_transport = std::move(g_transport);
    }
    old_keepalive.reset();
    // old_session destroyed first (stack unwind order), then old_transport.
    // Correct.
}

namespace {

// #195: before the watchdogs are armed and the provider reports ready, so a
// restart leaves no output as last commanded unless the config says leave.
void apply_outputs_policy(crumbs::Session &session, const ProviderConfig &config,
                          const std::vector<inventory::InventoryDevice> &devices,
                          std::map<std::string, std::string> &metrics) {
    for (const auto &device : devices) {
        const std::string &id = device.descriptor.device_id();
        if (config.outputs_on_startup == OutputsOnStartup::Leave) {
            metrics[id] = "left";
            continue;
        }
        const safe_outputs::Result result = safe_outputs::drive(session, device);
        metrics[id] = safe_outputs::to_metric(result);
        if (result.ok) {
            logging::info("device " + id + ": outputs set safe");
        } else {
            logging::warning("device " + id + ": safe outputs not set: " + result.failures);
        }
    }
}

// A first reading of each armed watchdog, taken right after arming, so health
// has one before the runtime's first read: its startup check warns about a
// disarmed watchdog on an actuating device (anolis#297). A device that does
// not answer gets no reading; the keys stay absent until one succeeds. A device
// whose last operation failed is skipped, so a bus that went dark during
// startup costs no further blocked query (#166).
void seed_watchdog_readings(crumbs::Session &session, const std::vector<inventory::InventoryDevice> &devices,
                            std::map<std::string, WatchdogReading> &readings) {
    for (const auto &device : devices) {
        if (device.command_watchdog_ms <= 0 || !watchdog::capability_supported(device) ||
            session.last_op_failed(static_cast<uint8_t>(device.address))) {
            continue;
        }
        watchdog::WatchdogStatus status;
        if (watchdog::query_status(session, device, status)) {
            readings[device.descriptor.device_id()] = WatchdogReading{status, std::chrono::steady_clock::now()};
        }
    }
}

// `deadline` is read only on the Linux hardware path. Other builds serve only a
// mock:// bus_path and refuse a hardware one (#200).
void initialize_until(const ProviderConfig &config,
                      [[maybe_unused]] std::optional<std::chrono::steady_clock::time_point> deadline) {
    RuntimeState state;
    state.config = config;
    state.started_at = std::chrono::system_clock::now();

#if defined(__linux__)
    if (!is_mock_mode(config)) {
        // Hardware path: check what the bus needs from the host, then open one
        // live CRUMBS session and derive the runtime inventory from an immediate
        // discovery pass on that bus. A host that cannot serve the bus leaves
        // the provider up and not ready rather than exiting.
        state.host_requirements = check_host(config);
        if (anolis::provider_sdk::host_check::exit_code(state.host_requirements) != 0) {
            const std::string reason = "host requirements unmet: " + summarize_unmet(state.host_requirements);
            publish_not_ready(std::move(state), reason);
            return;
        }

        auto transport = crumbs::make_linux_transport(config.bus_path);
        auto sess = std::make_unique<crumbs::Session>(*transport, crumbs::make_session_options(config));

        const crumbs::SessionStatus open_status = sess->open();
        if (!open_status) {
            publish_not_ready(std::move(state),
                              "failed to open CRUMBS bus '" + config.bus_path + "': " + open_status.message);
            return;
        }

        startup::DiscoveryResult discovery = startup::run_discovery(*sess, config, deadline);
        apply_outputs_policy(*sess, config, discovery.devices, state.safe_outputs);

        // Arm configured firmware command watchdogs once the roster is known
        // (#112). Capability gating and failure logging live in the helper.
        for (const auto &device : discovery.devices) {
            watchdog::arm_if_configured(*sess, device, "startup");
        }
        seed_watchdog_readings(*sess, discovery.devices, state.watchdog_readings);
        auto keepalive = std::make_unique<watchdog::Keepalive>(*sess, discovery.devices);

        state.devices = std::move(discovery.devices);
        state.inventory_mode = discovery.inventory_mode;
        state.unsupported_probe_count = static_cast<int>(discovery.unsupported_probes.size());
        state.missing_expected_ids = std::move(discovery.missing_expected_ids);
        state.missing_expected_details = std::move(discovery.missing_expected_details);
        state.ready = true;
        state.ready_at = std::chrono::system_clock::now();
        state.startup_message =
            build_startup_message(static_cast<int>(state.devices.size()), state.unsupported_probe_count,
                                  state.missing_expected_ids, state.inventory_mode);

        logging::info(state.startup_message);

        std::unique_ptr<crumbs::Session> old_session;
        std::unique_ptr<crumbs::Transport> old_transport;
        std::unique_ptr<watchdog::Keepalive> old_keepalive;
        keepalive->start();
        {
            // Publish the new runtime snapshot and its session together so callers
            // do not see a new inventory with an old session, or vice versa.
            std::lock_guard<std::mutex> lock(g_mutex);
            g_state = std::move(state);
            old_keepalive = std::move(g_keepalive);
            old_session = std::move(g_session);
            old_transport = std::move(g_transport);
            g_session = std::move(sess);
            g_transport = std::move(transport);
            g_keepalive = std::move(keepalive);
        }
        old_keepalive.reset();
        // Old session/transport destroyed here, outside the lock.
        return;
    }
#else
    if (!is_mock_mode(config)) {
        // Only Linux builds have a hardware bus. Serving the config-seeded
        // inventory here would answer for devices nobody is talking to, so a
        // hardware bus_path leaves the provider up and not ready, as an
        // unusable bus does on Linux (#200).
        publish_not_ready(std::move(state), "hardware bus_path '" + config.bus_path +
                                                "' needs a Linux build; this build serves only a mock:// bus_path");
        return;
    }
#endif

    // Mock / config-seeded path: build inventory from config without bus access.
    state.devices = inventory::build_seed_inventory(config);
    state.inventory_mode = inventory::to_string(inventory::InventorySource::ConfigSeeded);
    state.unsupported_probe_count = 0;
    state.ready = true;
    state.ready_at = std::chrono::system_clock::now();
    state.startup_message = "config-seeded inventory (mock mode)";

    // Stand up a mock CRUMBS session over a canned bus so reads/calls exercise
    // the real transport + CRUMBS decode path (not a synthesized RawFrame),
    // returning real declared data. A fault spec on the mock:// query wraps the
    // canned bus in the fault-injecting decorator (anolishq/anolis#99); plain
    // mock:// is a clean, fault-free device. Inventory stays config-seeded above.
    auto [bus_path, fault_query] = anolis::provider_sdk::i2c::split_bus_query(config.bus_path);
    auto canned = std::make_unique<crumbs::CrumbsCannedBus>(bus_path);
    for (const auto &device : state.devices) {
        canned->add_device(static_cast<uint8_t>(device.address), inventory::bread_type_id(device.type));
    }
    std::unique_ptr<anolis::provider_sdk::i2c::I2cBus> bus;
    const auto fault_spec = anolis::provider_sdk::i2c::FaultSpec::parse(fault_query);
    if (fault_spec.any()) {
        bus = std::make_unique<anolis::provider_sdk::i2c::FaultInjectingI2cBus>(std::move(canned), fault_spec);
    } else {
        bus = std::move(canned);
    }
    auto transport = std::make_unique<crumbs::CrumbsTransport>(std::move(bus));
    auto sess = std::make_unique<crumbs::Session>(*transport, crumbs::make_session_options(config));
    const crumbs::SessionStatus open_status = sess->open();
    if (!open_status) {
        throw std::runtime_error("failed to open mock CRUMBS bus '" + config.bus_path + "': " + open_status.message);
    }

    // Mirror the hardware path so mock rehearsals exercise the safe outputs
    // and watchdog arming (the canned bus simulates both).
    apply_outputs_policy(*sess, config, state.devices, state.safe_outputs);
    for (const auto &device : state.devices) {
        watchdog::arm_if_configured(*sess, device, "startup");
    }
    seed_watchdog_readings(*sess, state.devices, state.watchdog_readings);
    auto keepalive = std::make_unique<watchdog::Keepalive>(*sess, state.devices);

    std::unique_ptr<crumbs::Session> old_session;
    std::unique_ptr<crumbs::Transport> old_transport;
    std::unique_ptr<watchdog::Keepalive> old_keepalive;
    keepalive->start();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_state = std::move(state);
        old_keepalive = std::move(g_keepalive);
        old_session = std::move(g_session);
        old_transport = std::move(g_transport);
        g_session = std::move(sess);
        g_transport = std::move(transport);
        g_keepalive = std::move(keepalive);
    }
    old_keepalive.reset();
    // Old session/transport destroyed here, outside the lock.
}

}  // namespace

void initialize(const ProviderConfig &config, std::chrono::milliseconds budget) {
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (budget.count() > 0) {
        deadline = std::chrono::steady_clock::now() + std::max(budget - kDiscoveryMargin, std::chrono::milliseconds{0});
    }
    try {
        initialize_until(config, deadline);
    } catch (const std::exception &e) {
        RuntimeState state;
        state.config = config;
        state.started_at = std::chrono::system_clock::now();
        publish_not_ready(std::move(state), std::string("start-up failed: ") + e.what());
    }
}

void record_safe_outputs(const std::string &device_id, std::string metric) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.safe_outputs[device_id] = std::move(metric);
}

void record_watchdog_reading(const std::string &device_id, const watchdog::WatchdogStatus &status,
                             std::chrono::steady_clock::time_point received) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state.watchdog_readings[device_id] = WatchdogReading{status, received};
}

RuntimeState snapshot() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_state;
}

crumbs::Session *session() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_session.get();
}

void note_contact(const std::string &device_id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_keepalive) {
        g_keepalive->contacted(device_id);
    }
}

KeepaliveHold::KeepaliveHold(std::string device_id) : device_id_(std::move(device_id)) {
    const std::lock_guard<std::mutex> lock(g_mutex);
    if (g_keepalive) {
        g_keepalive->hold(device_id_);
    }
}

KeepaliveHold::~KeepaliveHold() {
    const std::lock_guard<std::mutex> lock(g_mutex);
    if (g_keepalive) {
        g_keepalive->release(device_id_);
    }
}

}  // namespace anolis_provider_bread::runtime
