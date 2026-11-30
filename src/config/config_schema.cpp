#include "config/config_schema.hpp"

/**
 * @file config_schema.cpp
 * @brief The declare-once config schema for anolis-provider-bread.
 *
 * Titles, defaults, and placeholders carry the form-authoring knowledge the
 * workbench previously hardcoded in its provider catalog — a client renders
 * config forms from this schema alone (anolis-workbench#270).
 */

namespace anolis_provider_bread {

namespace cfg = anolis::provider_sdk::config;

namespace {

constexpr const char *kIdentifierPattern = "^[A-Za-z0-9_.-]{1,64}$";

cfg::Schema build_schema() {
    cfg::Object provider(cfg::Openness::Closed);
    provider.field(cfg::string_field("name")
                       .title("Provider name")
                       .description("Stable identifier for this provider instance.")
                       .pattern(kIdentifierPattern)
                       .default_string("anolis-provider-bread"));
    provider.field(cfg::string_field("outputs_on_startup")
                       .title("Outputs on startup")
                       .enum_value("safe", "Drive outputs safe")
                       .enum_value("leave", "Leave outputs as they are")
                       .default_string("safe")
                       .description("What the provider does to device outputs when it starts, and when a device "
                                    "comes back after I/O failures. safe sets each DCMT to open loop at PWM 0 and "
                                    "each RLHT to setpoints 0, open loop and duty 0. leave keeps them as they are, "
                                    "for a process that must not be interrupted by a restart; set it together with "
                                    "the runtime's safety.on_startup: leave."));

    cfg::Object hardware(cfg::Openness::Closed);
    hardware.field(cfg::string_field("bus_path")
                       .required()
                       .non_empty()
                       .title("I2C bus path")
                       .placeholder("/dev/i2c-1 or mock://name"));
    hardware.field(cfg::integer_field("query_delay_us")
                       .title("Query delay (µs)")
                       .description("Delay between a CRUMBS query write and its reply read.")
                       .min_int(1)
                       .max_int(2147483647)
                       .default_int(10000));
    hardware.field(cfg::integer_field("timeout_ms")
                       .title("Reply timeout (ms)")
                       .description("How long to wait for a device's CRUMBS reply before the read fails.")
                       .min_int(1)
                       .max_int(2147483647)
                       .default_int(100));
    hardware.field(
        cfg::integer_field("retry_count").title("I/O retries").min_int(0).max_int(2147483647).default_int(2));
    hardware.field(cfg::integer_field("max_bus_hz")
                       .title("Maximum bus clock (Hz)")
                       .description("The highest I2C clock these devices tolerate on this machine. --check-host and "
                                    "startup compare it with the bus's configured clock; unset skips that check.")
                       .min_int(1)
                       .max_int(5000000));

    cfg::Object discovery(cfg::Openness::Closed);
    discovery.field(cfg::string_field("mode")
                        .required()
                        .title("Discovery mode")
                        .enum_value("scan", "Scan the bus")
                        .enum_value("manual", "Manual address list")
                        .default_string("manual")
                        .description("Discovery runs once, when the provider starts: manual probes exactly "
                                     "the listed addresses; scan walks the bus. The devices it finds are the "
                                     "provider's device list, which the runtime registers. A device that "
                                     "comes up later is found at the next provider restart."));
    discovery.array("addresses",
                    cfg::Array::of_scalars(cfg::i2c_address_field("address"))
                        .min_items(1)
                        .unique()
                        .title("Manual addresses")
                        .description("Probed in order when mode is manual; duplicates rejected."),
                    cfg::Presence::Optional);
    // Manual discovery turns the address list into part of the contract;
    // scan must not carry one (a quietly-ignored list would mask config drift).
    discovery.when("mode", "manual", cfg::When().require("addresses"));
    discovery.when("mode", "scan", cfg::When().forbid("addresses"));

    cfg::Object device(cfg::Openness::Closed);
    device.field(cfg::string_field("id")
                     .required()
                     .unique()
                     .title("Device id")
                     .description("Stable device identifier; unique across devices.")
                     .pattern(kIdentifierPattern));
    device.field(cfg::string_field("type")
                     .required()
                     .title("Device type")
                     .enum_value("rlht", "RLHT Heater")
                     .enum_value("dcmt", "DCMT Motor"));
    device.field(cfg::string_field("label").non_empty().title("Label").description(
        "Human-readable label; defaults to the device id."));
    device.field(cfg::i2c_address_field("address")
                     .required()
                     .unique()
                     .title("I2C address")
                     .description("7-bit address in the 0x08-0x77 range; unique across devices."));
    device.field(cfg::integer_field("command_watchdog_ms")
                     .title("Command watchdog (ms)")
                     .description("Firmware command-watchdog timeout; 0 never arms. Wire field is u16.")
                     .min_int(0)
                     .max_int(65535)
                     .default_int(0));
    device.field(cfg::boolean_field("command_watchdog_lease")
                     .title("Command watchdog lease")
                     .description("Arm the command watchdog as a commands-only lease, on firmware that advertises "
                                  "WATCHDOG_LEASE: only actuating commands refresh it, not polls, so the runtime "
                                  "must send one more often than command_watchdog_ms, or the board trips and takes "
                                  "its safe state. That includes an idle machine, in MANUAL with no calls. Without "
                                  "the capability it is armed as before, with a warning.")
                     .default_bool(false));
    device.field(cfg::boolean_field("encoders")
                     .title("Encoders fitted")
                     .description("DCMT only. false when the motors have no encoders: the closed-loop modes, "
                                  "set_setpoint and the PID tuning functions are left out for this device, "
                                  "since the firmware advertises them either way.")
                     .default_bool(true));
    // RLHT has no motors, so no encoders (#184).
    device.when("type", "rlht", cfg::When().forbid("encoders"));

    cfg::Object root(cfg::Openness::Closed);
    root.child("provider", std::move(provider));
    root.child("hardware", std::move(hardware), cfg::Presence::Required);
    root.child("discovery", std::move(discovery), cfg::Presence::Required);
    root.array("devices", cfg::Array::of_objects(std::move(device)));

    return cfg::Schema(std::move(root))
        .title("anolis-provider-bread configuration")
        .description("BREAD-over-CRUMBS hardware devices (RLHT, DCMT) on a shared I2C bus.");
}

}  // namespace

const cfg::Schema &provider_schema() {
    static const cfg::Schema schema = build_schema();
    return schema;
}

}  // namespace anolis_provider_bread
