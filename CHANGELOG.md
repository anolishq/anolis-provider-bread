# Changelog

All notable changes to `anolis-provider-bread` are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project follows [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

Historical note: this changelog was written retrospectively from git history at the
time of the first tagged release (`v0.1.0`). Earlier development was tracked in
commit messages only.

---

## [Unreleased]

## [0.18.0] - 2026-12-28

A minor release, because a setpoint 0.17.0 accepted is now refused. It works
with the same firmware as 0.17.0 (RLHT module major 1, DCMT major 5), and a
configuration written for 0.17.0 loads unchanged.

Upgrade notes:

- RLHT `set_setpoints` refuses -3276.8 C, which is the "no reading" sentinel and
  not a temperature. The lowest setpoint is now -3276.7 C (#285).
- With `command_watchdog_lease`, the start-up keepalive no longer makes the first
  command to a device look failed when the device applied it (#306). A slow call
  now delays the keepalive, so on a bus where reads time out a short
  `command_watchdog_ms` can trip before the first applied command. Set it above
  about 4 x (`retry_count` + 1) x (`timeout_ms` + `query_delay_us` / 1000). That
  is 1320 ms at the default bus settings, and 2640 ms at 150 ms, 15000 us and 3
  retries. It allows for the longest case I timed, an RLHT that recovers.
- A mock check that sets a positive RLHT setpoint in open loop is now refused as
  `WRONG_MODE`, as the real board refuses it (#281).

### Changed

- Provider SDK 0.9.0 and with it anolis-protocol 1.11.0. Reads, calls and
  startup run on one device thread of their own, still one at a time and in
  arrival order. The provider does not offer capability `will`.
- A release appears only once all its files are attached. It used to be
  published first, and `SHA256SUMS` left out the arm64 tarball until a later
  step replaced it, so an arm64 install in between failed.
- Releases no longer include `manifest.json` and `manifest-linux-arm64.json`.
  `SHA256SUMS` has the same checksums.
- `motor1_value` and `motor2_value` no longer describe themselves as measured
  in every mode. In open loop they are the PWM the board applies, so a stalled
  motor reads the same as a turning one (anolishq/anolis#254). Only the
  description changes.
- The mock RLHT refuses `set_setpoints` with a setpoint above 0 outside
  closed loop as `WRONG_MODE`, storing neither, as Slice_RLHT with
  `RLHT_CAP_SETPOINT_LIMITS` does, and accepts two at or below 0 there, as
  firmware since feastorg/Slice_RLHT#97 does (#281). A mock check that sets
  a positive setpoint in open loop now sees the refusal the real board gives.
- The mock RLHT zeroes both setpoints on entering open loop from another
  mode, as Slice_RLHT does since feastorg/Slice_RLHT#95, so a readback after
  the heater is turned off shows 0. A SET_MODE open while already open leaves
  them.
- A release fails when a binary lacks the hardening its compiler adds by
  default: a position-independent executable, full RELRO, a non-executable
  stack, the stack protector and fortified libc calls (anolishq/anolis#97).
  The released binaries have all of these. The dry run on a pull request
  checks them too.

### Fixed

- With `command_watchdog_lease`, a command sent before the device's first applied
  one could be reported as failed although the device applied it:
  `unconfirmed: the device counted another command`. A device that recovered in
  that time could be left in FAULT with `safe outputs not set`. The start-up
  keepalive's own SET_WATCHDOG could come between a command and its
  confirmation. It now goes before or after (#306). A slow call delays it by as
  long as the call takes, so on a bus where reads time out, a short
  `command_watchdog_ms` can trip before the first applied command. The upgrade
  notes say how short.
- When the provider starts but cannot serve its bus, `GetHealth` gives the
  reason in `provider.message`, such as an unmet `i2c.bus_present` (#298). The
  SDK replaced it with `startup degraded: N of N devices failed to initialize`.
- RLHT `set_setpoints` now declares and enforces a minimum of -3276.7 C
  per setpoint, not -3276.8. -3276.8 is deci -32768, `BREAD_INVALID_I16`,
  the "no reading" sentinel, so a setpoint sent at the old minimum read back
  as 0.0 with `QUALITY_FAULT`; it is now `OUT_OF_RANGE` and not sent (#285).

## [0.17.0] - 2026-12-01

A minor release: one new RLHT function. It works with the same firmware as
0.16.0 (RLHT module major 1, DCMT major 5).

Upgrade notes:

- `set_pid_pct_x100` is offered only where the RLHT firmware advertises
  `RLHT_CAP_PID_PERCENT`, which Slice_RLHT `main` does from 8be2ca3
  (feastorg/Slice_RLHT#99). On earlier firmware it is absent, and a caller
  keeps the ms gains: `set_pid_x1000` where `RLHT_CAP_PID_X1000` is
  advertised, else `set_pid_x10`.
- The mock RLHT now offers 10 functions, so a check that counts the mock's
  functions needs updating.

### Added

- RLHT `set_pid_pct_x100` (function 10, `CATEGORY_CONFIG`): PID gains in
  percent of the relay period (SET_PID_PCT), offered where the firmware
  advertises `RLHT_CAP_PID_PERCENT`. Its six arguments are each heater's
  `kp`, `ki` and `kd` x100 (0-65535, so 0 to 655.35): kp in % of the period
  per C, ki per (C s), kd in % s per C. The firmware keeps them across a
  period change; whichever of `set_pid_x10`/`set_pid_x1000` and
  `set_pid_pct_x100` came last sets the gains. The mock RLHT advertises the
  capability, so it offers 10 functions.

### Changed

- Builds against bread-crumbs-contracts 0.16.0, which adds SET_PID_PCT and
  `RLHT_CAP_PID_PERCENT`. RLHT and DCMT module majors are unchanged.
- `set_pid_x10` and `set_pid_x1000` now state their units: relay on-time in
  ms, kp in ms/C, ki in ms/(C s), kd in ms s/C.
- `docs/troubleshooting.md`: the safe outputs' 0 / 0 `set_setpoints` is
  accepted in open loop by Slice_RLHT firmware since feastorg/Slice_RLHT#97,
  so its `WRONG_MODE` warning appears only on earlier firmware with
  `RLHT_CAP_SETPOINT_LIMITS`. `set_pid_pct_x100` joins the caps-gated
  functions in the baseline-fallback table.

## [0.16.0] - 2026-12-01

A minor release: one new DCMT function and a fuller mock RLHT. It works with
the same firmware as 0.15.0 (DCMT module major 5).

Upgrade notes:

- `set_speed_ff` is offered only where the DCMT firmware advertises
  `DCMT_CAP_SPEED_FEEDFORWARD`, which Slice_DCMT `main` (f036781 or later)
  does in its speed-loop builds. The firmware keeps the values in RAM only,
  so a controller sends them after every boot.
- The mocks changed, which a check written against them may notice:
  - the mock DCMT offers 10 functions, `set_speed_ff` among them;
  - the mock RLHT offers functions 7 to 9 and a `faults` signal, and its
    `set_confirmation` health reads `acknowledged` (was `delivery_only`);
  - a mock RLHT configured with `command_watchdog_ms` now arms its command
    watchdog, where it used to log that it would not.

### Added

- DCMT `set_speed_ff` (function 10, `CATEGORY_CONFIG`): the speed loop's
  per-motor feedforward (SET_SPEED_FF), offered where the firmware advertises
  `DCMT_CAP_SPEED_FEEDFORWARD` and a motor can run the speed loop. Its six
  arguments are each motor's `static` PWM (0-255), `rpm_per_pwm_x1000`
  (0-65535; 0 is no speed term) and `trim`, the bound on the PI trim (0-255;
  255 is no bound). The firmware keeps the values in RAM only and runs a plain
  PI until it gets them, so send it after every boot. It does not feed a
  command-watchdog lease. The mock DCMT advertises the capability.

### Changed

- The mock RLHT advertises what Slice_RLHT main does, less the e-stop count
  (the mock's GET_STATE carries none): the latching command watchdog with its
  lease, refusals, e-stop hold, setpoint limits, latched faults and the x1000
  SET_PID. So `clear_watchdog_trip` (7), `clear_faults` (8) and
  `set_pid_x1000` (9) are offered, a tree that sets heater gains with
  `set_pid_x1000` runs against the mock, and its SETs report
  `set_confirmation: acknowledged`. Function ids stay contiguous, as
  conformance's per-type numbering wants.

## [0.15.0] - 2026-12-01

0.15.0 is a minor release because it breaks compatibility: it builds against
bread-crumbs-contracts 0.15.0 and speaks DCMT module major 5 (one control mode
per motor), so it refuses DCMT firmware of any other major. While the provider
is 0.x, that takes the minor bump.

Upgrade notes for operators:

- **Flash the DCMT firmware and deploy this provider together.** Use Slice_DCMT
  built against contracts 0.15 (module major 5): `main` at f036781 or later
  (feastorg/Slice_DCMT#132). Earlier `main` is major 4, and the
  `feat/per-motor-modes` commit f594f68 pins contracts `^0.14.0` and does not
  build on its own. This provider refuses major-4
  firmware, and 0.14.0 refuses major 5; until both move, the DCMT is reported
  missing. RLHT is unchanged at module major 1.
- **`set_mode` is unchanged** and sets both motors, so mode hooks and safe
  states keep working. Its allowed modes are those both motors can run, so on a
  build with one encoder it offers `open_loop` only; set one motor's mode with
  the new `set_motor_modes`, offered where a motor can close a loop.
- **A motor runs a closed loop only with its encoder bit.** The firmware
  advertises each motor's encoder (`DCMT_CAP_ENCODER_Mn`); a motor without one
  is offered open loop only.
- **`set_open_loop` to a motor in a closed loop must send 0 for it**; the
  firmware refuses a nonzero PWM there as `WRONG_MODE`, applying neither motor.

### Changed

- **Breaking, DCMT module major 5** (bread-crumbs-contracts 0.15.0,
  feastorg/bread-crumbs-contracts#88): each motor has its own control mode,
  so one motor can run a closed loop while the other stays open loop. The
  provider accepts only DCMT firmware built against contracts 0.15 or later
  and refuses major 4; flash the DCMT firmware and deploy this provider
  together. RLHT is unchanged.
  - GET_STATE is 20 bytes with `mode1` and `mode2`. Each motor's
    `motorN_value` and `motorN_target` follow its own mode: PWM in open loop,
    the encoder count or speed in a closed loop, the target from
    GET_SETPOINTS only for a motor in a closed loop. New signals
    `motor1_mode` and `motor2_mode`; `mode` reads the common mode, or `mixed`
    while they differ. The GET_SETPOINTS cache keys on both modes.
  - `set_mode` sends the 2-byte SET_MODE with its `mode` for both motors, so
    existing mode hooks and safe states work unchanged. New
    `set_motor_modes` (function 9, `CATEGORY_CONFIG`), offered where a motor
    can close a loop, sends `motor1_mode` and `motor2_mode`, both required.
  - A motor may run a closed loop only where the firmware has the loop and
    that motor's `DCMT_CAP_ENCODER_Mn` is set. `set_motor_modes`' allowed
    values follow that per motor, and `set_mode`'s `mode` lists the loops both
    motors can run. With no motor able to close a loop, `set_setpoint`, the
    PID functions and `set_motor_modes` are not offered. `encoders: false`
    still refuses any closed mode, on either motor.
  - The mock DCMT advertises both encoders and runs as an ideal plant: it
    keeps SET_SETPOINT's setpoints, reports a closed-loop motor at its
    setpoint, and refuses a nonzero PWM for a closed-loop motor.
  - Firmware refuses a nonzero `set_open_loop` PWM for a motor in a closed
    loop as `WRONG_MODE`, applying neither.

## [0.14.0] - 2026-11-30

0.14.0 is a minor release because it breaks compatibility: it builds against
bread-crumbs-contracts 0.14.0 and speaks DCMT module major 4, so it refuses
DCMT firmware built against earlier contracts. While the provider is 0.x,
that takes the minor bump.

Upgrade notes for operators:

- **Flash the DCMT firmware and deploy this provider together.** Use
  Slice_DCMT built against contracts 0.14 (module major 4). Until a board is
  reflashed, this provider refuses it as `IncompatibleModuleMajor` and
  reports it missing. An older provider likewise refuses a reflashed board.
  RLHT is unchanged at module major 1; either provider accepts it.
- **`set_setpoint` now needs `loop`** (`position` or `speed`); a call without
  it is `INVALID_ARGUMENT`.
- **Encoder counts:** `motorN_position` appears only where the firmware
  advertises that motor's encoder and the device is not configured with
  `encoders: false`.
- **Analog inputs:** on a board with one analog port, list the other port's
  `input_*` signals in the machine's `health.excluded_signals`, or health
  reads `STALE`.
- **The command watchdog lease is opt-in** (`devices[].command_watchdog_lease`).
  Under it, polls no longer feed the watchdog, and an idle machine trips.

### Added

- DCMT `motor1_position` and `motor2_position`: each motor's encoder count,
  read from GET_STATE in every mode, open loop included (#217). In open loop
  `motorN_value` is the PWM, so an open-loop motor's encoder was not visible;
  now a host can see a jam, the count not moving under PWM. Each is offered
  where the firmware advertises that motor's `DCMT_CAP_ENCODER_M1` or
  `DCMT_CAP_ENCODER_M2` (contracts 0.14), independent of the closed-loop
  caps, so an open-loop build with one encoder offers that motor's count
  only. The count is the full i32 and wraps modulo 2^32: take the difference
  between reads as int32. `devices[].encoders: false` strips both. No new
  query, and not in the default read set.
- RLHT `set_pid_x1000` (function 9), on firmware advertising
  `RLHT_CAP_PID_X1000` (contracts 0.11, #217): the 12-byte SET_PID, six u16
  gains x1000 (0 to 65.535), beside `set_pid_x10`, which still sends the
  6-byte x10 form. Older firmware would read the wide form's first 6 bytes
  as x10 gains, so the function is offered only where advertised.
- DCMT analog inputs (contracts 0.12, #217), on firmware advertising
  `DCMT_CAP_INPUTS`, which Slice_DCMT builds with an analog port do:
  `input_p1a`, `input_p1b`, `input_p2a` and `input_p2b`, the raw averaged ADC
  counts of each encoder-header pin, and `input_adc_bits`, their resolution.
  The provider converts nothing. One GET_INPUTS serves them all, sent when one
  is asked for; anolis polls every signal by id, so under anolis that is one
  more query per poll on a board advertising the capability. A pin not
  built as analog, or without a reading yet, reads with `QUALITY_UNKNOWN`, as
  does every input signal when the query fails; GET_INPUTS is a side query,
  so its failure arms no recovery. anolis counts `UNKNOWN` as
  stale, so on a board with one analog port, list the other port's two input
  signals in the machine's `health.excluded_signals`, or its health reads
  `STALE`.
- Latched faults (contracts 0.11), on firmware advertising `DCMT_CAP_FAULTS`
  or `RLHT_CAP_FAULTS` (#217). A `faults` signal reports GET_FAULTS's bits as
  the firmware gives them (`DCMT_FAULT_*`, `RLHT_FAULT_*`), with one GET_FAULTS
  when the signal is asked for. anolis polls every signal by id, so under
  anolis that is one more query per device per poll. A reply that fails,
  carries no bits, or is not this device's GET_FAULTS reports it with
  `QUALITY_UNKNOWN`. `clear_faults` (function 8 on both
  families, `CATEGORY_CONFIG`, no arguments) sends CLEAR_FAULTS, an
  operator's acknowledgement like `clear_watchdog_trip`. A command refused
  with `BREAD_REFUSE_FAULT` now names `FAULT` instead of `0x08`. The mock
  DCMT advertises `DCMT_CAP_FAULTS`, as encoder builds of Slice_DCMT `main`
  do.
- `devices[].command_watchdog_lease` (default false) arms the command
  watchdog as a commands-only lease, on firmware that advertises
  `DCMT_CAP_WATCHDOG_LEASE` or `RLHT_CAP_WATCHDOG_LEASE` (contracts 0.11,
  #217). Polls then no longer feed it: only the type's actuating commands
  and SET_WATCHDOG do, so a control path that stops while polling goes on
  lets the watchdog trip. The runtime must send an actuating call more often
  than `command_watchdog_ms`, or the board trips and takes its safe state;
  an idle machine, in MANUAL with no calls, trips too. Until the runtime's
  first applied call that feeds the lease after arming, the keepalive (#192)
  re-sends the lease's SET_WATCHDOG instead of polling. Only the commands the
  firmware counts feed it: DCMT `set_open_loop`, `set_brake`, `set_mode` and
  `set_setpoint`; RLHT `set_mode`, `set_setpoints` and `set_open_duty_pct`.
  A read does not end the keepalive, nor does a PID, period or thermocouple
  setting, nor `clear_watchdog_trip`. Before `clear_watchdog_trip` the
  provider re-sends the lease, since CLEAR_WATCHDOG_TRIP stamps no liveness under one and an
  idle board would trip straight back. Health reports `watchdog_lease`. On
  firmware without the capability the watchdog is armed as before, fed by
  any traffic, with a warning. Firmware built with `*_WATCHDOG_BOOT_MS`
  boots armed with no lease, so a reboot the provider does not see as an I/O
  failure leaves the board without one until the next re-arm. The mock DCMT
  now advertises `DCMT_CAP_WATCHDOG_LEASE`, as Slice_DCMT `main` does.

### Changed

- **Breaking, DCMT module major 4** (bread-crumbs-contracts 0.14.0, #217).
  The provider accepts only DCMT firmware built against contracts 0.14 or
  later and refuses major 3 as `IncompatibleModuleMajor`; flash the DCMT
  firmware and deploy this provider together. RLHT is unchanged.
  - GET_STATE is 19 bytes. `motorN_brake` and `estop` come from its `flags`
    byte. `motorN_value` in `closed_position` is the encoder count, now
    32-bit, wrapping modulo 2^32.
  - In the closed-loop modes `motorN_target` comes from GET_SETPOINTS, the
    loop's stored setpoint. The reply is cached per device, as the contracts
    ask. It is reused only while GET_STATE's flags are clear (no brake,
    e-stop or fault; a hold moves the position setpoints every pass) and its
    mode and flags are unchanged. It is read again after a successful call,
    after any failed I/O on the address, or once it is 10 s old. It is a side
    query (#265): when it fails, the targets read 0 with `QUALITY_UNKNOWN` and
    nothing is marked. In open loop the target is the PWM and nothing extra is
    sent.
  - `set_setpoint` sends the one 9-byte SET_SETPOINT,
    `[loop][target1:i32][target2:i32]`, and its `loop` argument is now
    required, listing the loops the firmware advertises: no default writes
    the right loop in both modes. Position targets are within
    ±16,777,215 counts (`DCMT_POSITION_TARGET_MAX`) and speed targets within
    ±32,767 RPM; outside is `OUT_OF_RANGE`. A call without `loop` is now
    `INVALID_ARGUMENT`.
  - `DCMT_CAP_SETPOINT_LOOP` is gone from the contracts, and with it the
    4- and 5-byte forms.

- **Breaking:** builds against bread-crumbs-contracts 0.13.0 and CRUMBS
  0.17.0 (from 0.9.0 and 0.16.0), the versions Slice_DCMT and Slice_RLHT
  `main` build against (#217). DCMT's module major is now 3, so the
  provider accepts only DCMT firmware built against contracts 0.13 or
  later, and refuses earlier firmware as `IncompatibleModuleMajor`, reported
  missing. The provider then sends a refused board nothing: no safe outputs,
  no watchdog arming and none of the runtime's calls, after the startup
  probe. A board left running keeps doing what it was doing until its command
  watchdog, if armed, trips: within `command_watchdog_ms` of the provider's
  last read, on a board an earlier provider armed. Flash the DCMT firmware
  before deploying this release. RLHT's module major stays 1. Under major 3,
  `set_speed_pid_x1000`'s gains mean PWM per RPM of speed error (`kp`) and
  PWM per RPM-second (`ki`), and `kd` is ignored; the payload is unchanged.
  Nothing else the provider sends or reads changes. CRUMBS 0.16.2 and
  contracts 0.9.1 are relicensed from AGPL-3.0-or-later to MPL-2.0.

- The declared CMake minimum is now 3.24, in `CMakeLists.txt` and
  `CMakePresets.json`, matching `docs/build.md`. Every dependency fetch passes
  `DOWNLOAD_EXTRACT_TIMESTAMP`, which CMake added in 3.24. On 3.20 to 3.23,
  configure stopped with a misleading `URL_HASH` error instead of naming the
  version (#200).

### Documentation

- `docs/troubleshooting.md` documents the device I/O counters. One session
  operation counts once. `io_failed` covers bus errors, timeouts, truncated
  frames and CRC mismatches. A reply with a valid CRC that the adapter cannot
  use counts in `io_ok` and `io_rejected`, and moves `last_seen`. The provider
  SDK's metrics contract had described that last case as `io_failed` (#240).

### Fixed

- A reply that arrives but fails its CRC is no longer taken as an outage
  (#217, feastorg/Slice_DCMT#119). Slice_DCMT fails 3-9 % of GET_STATE CRCs
  while its motor loop runs. A read whose every attempt failed its CRC marked
  the address failed, so the next success armed a recovery, which re-drove
  the board's safe outputs mid-run: at `retry_count: 3`, 9 % per attempt and
  a 2.5 s poll, about once every 9 hours per board if attempts fail
  independently. Such a read is still
  retried, counted as failed and reported as a failed read; it no longer
  marks the address or arms a recovery. A read that gets no reply still does.

- A failed operation inside the safe-output pass, or a failed side query,
  no longer makes the next read or call run the safe-output pass again (#265).
  Any success after a failure armed a recovery, and the recovery's pass ran
  after the runtime's next command, undoing it while the call answered OK.
  The pass now consumes a recovery it armed itself; one pending before it
  stands. Side queries, sent after a successful read or call of the same
  device, count in the stats but neither mark the address failed nor arm a
  recovery: GET_FAULTS, the DCMT brake check's GET_STATE before a motor
  command, and the watchdog status refresh. A failure on the pass's last
  step still leaves the address failed, so the next success, usually the
  runtime's next call, re-drives a board whose outputs did not get set, after
  that call.

- On RLHT firmware advertising `RLHT_CAP_SETPOINT_LIMITS` (contracts 0.11,
  Slice_RLHT `main`), the safe-output sequence's zero `set_setpoints` is
  refused as `WRONG_MODE` whenever the board is already in open loop, and the
  board keeps the setpoints it had, which heat at the next switch to closed
  loop. When both stored setpoints read back 0 or less, that refusal now
  counts as done, logged at INFO, and the device reports `safe_outputs: set`.
  Otherwise the step fails as before, and its message names the setpoints
  kept. Any other refusal, a step that never arrives, and `WRONG_MODE` from
  firmware without the capability still fail it (#217).

- `hardware.retry_count` is applied once per operation. It went to both the
  SDK's Linux I2C bus and the CRUMBS session, so an `EAGAIN` or `EINTR`
  retried at both layers. With the default of 2, one send could make 9 bus
  writes, and retries the bus absorbed never reached `io_retried_attempts`.
  The bus now has no retries of its own: a session operation makes at most
  `retry_count + 1` writes, and every one is counted (#198). A confirmed
  command is up to three session sends, so one ADPP call can still make up
  to `3 × (retry_count + 1)` writes. With the default, a write that meets
  three `EAGAIN`s in a row now fails, where it used to survive up to eight.
- A discovery scan retries a probe write the bus refuses as busy (`EAGAIN`
  or `EINTR`) up to `hardware.retry_count` times, as a session operation
  does. Since the fix above left the bus with no retries, one busy moment
  during discovery could leave a board off the roster until a restart.
- A Windows or macOS build given a hardware `bus_path` now stays up and not
  ready, with every configured device missing and the reason `needs a Linux
  build`. It used to serve the config-seeded inventory and report ready, as
  if the configured devices answered on that bus. `docs/build.md` runs the
  Windows binary against `config/ci.test.yaml` (a `mock://` bus) instead of
  `config/example.local.yaml` (#200).
- Each device now publishes every claim key the SDK gives for its address: the
  key for `bus_path` as configured and, when it differs, the key for the path it
  resolves to. A provider that names the same adapter through a symlink now
  collides with bread at the runtime's claim check instead of sharing the
  address (#225).
- The `discovery.mode` description in `--config-schema` now says discovery runs
  once, when the provider starts, that the devices it finds are the provider's
  device list, and that a device that comes up later is found at the next
  provider restart. It said only what manual and scan do, so the workbench
  showed no answer to when a scan happens (#180).
- A read or call with no CRUMBS session now fails with `no CRUMBS session
  (provider not ready; see its readiness for why)`. It blamed a build without
  hardware support, and no build lacks it: the session is missing only after a
  not-ready start-up (#200).

## [0.13.0] - 2026-11-13

0.13.0 is a minor release because a call bread used to accept can now fail:
`clear_watchdog_trip` reads the watchdog status back before it answers, and
fails when that read fails or still shows the trip. While the provider is 0.x,
that takes the minor bump, as in 0.12.0.

Upgrade notes for operators:

- **Upgrade the runtime and workbench first.** anolis 0.15.0 and
  anolis-workbench 0.33.4 read `watchdog_status_age_ms`; older ones read the
  now-cached `watchdog_armed` and `watchdog_tripped` as current.
- **`clear_watchdog_trip` can fail after sending the clear.** A read-back that
  fails answers `CODE_UNAVAILABLE`, "trip clear sent, but reading the watchdog
  status back failed; the clear may have reached the device". A device that
  still reports the trip answers `CODE_FAILED_PRECONDITION`, "trip clear sent,
  but the device still reports its watchdog tripped". A clear moves nothing,
  so retrying is safe.
- **Health no longer touches the bus.** A GetHealth on a dark bus no longer
  waits out a watchdog status query per armed device; it reports each one's
  last reading and its growing age.

### Changed

- **Health reports a cached watchdog reading and does no bus I/O** (#199).
  `device_health` used to query each armed device's watchdog status live,
  one device after another inside a single GetHealth. On a dark bus each query
  blocks about 1 s, and on 2026-11-11 a GetHealth from the workbench's health
  poll overran the runtime's 5000 ms timeout and bread was restarted (#238).
  Now:
  - startup reads each armed watchdog once after arming, unless the device's
    last operation failed, so health has a reading before the first read;
  - a successful read or call of a device refreshes its reading when there is
    none, when it is 5 s old or older, or when the device has just recovered,
    and a failed one never adds a status query;
  - health reports the last reading with its age in `watchdog_status_age_ms`,
    as anolis-provider-sdk 0.7.0's `docs/metrics.md` describes, and keeps
    it, with a growing age, after later reads fail;
  - a device found disarmed and untripped is re-armed on that read path
    instead of by a health read (#148);
  - `clear_watchdog_trip` reads the status back before it answers, and fails
    if the read-back fails or still reports the trip.

  Upgrade note: `watchdog_armed` and `watchdog_tripped` can now be an old
  reading. anolis 0.15.0 (anolishq/anolis#803) and anolis-workbench 0.33.4
  (anolishq/anolis-workbench#853) check `watchdog_status_age_ms`; older ones
  read these keys as current, so upgrade them first.

## [0.12.0] - 2026-11-11

0.12.0 is a minor release because calls bread used to accept can now be
refused: the SDK it builds on, now 0.7.0, checks a call's arguments against the
declared spec before bread's handler runs, and refuses a call whose deadline
has passed. `docs/versioning.md` counts an incompatible ADPP change as major;
while the provider is 0.x, breaking changes take the minor bump, as in 0.11.0.

Upgrade notes for operators:

- **Calls through the anolis runtime are unchanged.** The runtime checks every
  call against the same spec before sending it, so it refuses the same calls
  it did with 0.11.0.
- **A client that talks ADPP to bread directly** gets `CODE_INVALID_ARGUMENT`
  for an argument the function does not declare, which bread used to ignore,
  and for a number or bool whose type tag and field disagree, which bread read
  as zero and ran. It gets `CODE_DEADLINE_EXCEEDED` for a call past the
  `CallRequest.deadline` it sent. A call with several bad arguments can get a
  different code, because the SDK checks each argument in declared order.

### Changed

- anolis-provider-sdk 0.4.0 -> 0.7.0. What a client of bread sees:
  - A call's arguments are checked against the function's declared spec
    before bread's handler runs (semantics §8.3). An undeclared argument, a
    missing or wrongly typed one, or a value outside `allowed_values` is
    `CODE_INVALID_ARGUMENT`, and a value outside its bounds is
    `CODE_OUT_OF_RANGE`. Bread used to ignore an undeclared argument. The
    anolis runtime already checks calls against the same spec, so calls
    through it are refused as before.
  - Hello advertises `supports_deadlines` (semantics §8.4). A call whose
    `CallRequest.deadline` has already passed is `CODE_DEADLINE_EXCEEDED`
    before it reaches a device, and a malformed deadline is
    `CODE_INVALID_ARGUMENT`. A call that succeeds after its deadline is also
    answered `CODE_DEADLINE_EXCEEDED`, with `side_effects = possible` and no
    results: the call completed, so the device may have acted. A call that
    fails after its deadline keeps its own error. The anolis runtime sets no
    deadline, so this reaches only a client that sends one.
  - A reply over the 1 MiB frame cap is answered `CODE_RESOURCE_EXHAUSTED`,
    and bread keeps serving instead of exiting. Exit code 4 (a reply that
    failed to serialize) no longer occurs, and 5 means a failed write to
    standard output.
  - The SDK is now Apache-2.0. Bread stays AGPL-3.0.

  Not taken up here: the I2C claim still uses `i2c::claim_key`, so two
  spellings of one bus path are not yet caught. Bread does not yet meet two
  rules the SDK's metrics contract now sets for the watchdog: the
  `watchdog_*` health keys still come from a live read (#199), and
  `clear_watchdog_trip` returns on the device's ack without reading the
  status back, where the contract asks it to read back and fail if the trip
  is still shown.

## [0.11.0] - 2026-11-09

0.11.0 is a minor release because `set_tc_select`'s arguments are renamed, so a
caller using the old names is refused. `docs/versioning.md` counts an
incompatible ADPP change as major; while the provider is 0.x, breaking changes
take the minor bump, as in 0.8.0.

Upgrade notes for operators:

- **Call `set_tc_select` with `channel1_thermocouple` and
  `channel2_thermocouple`.** `tc1_index` and `tc2_index` are refused with
  `CODE_INVALID_ARGUMENT`. A behavior tree, mode-transition hook or script that
  sends the old names has to change in the same upgrade.

### Changed

- **BREAKING: RLHT `set_tc_select` takes `channel1_thermocouple` and
  `channel2_thermocouple`, each 1 or 2** (#221). The arguments were `tc1_index`
  and `tc2_index`, declared 0 to 255, although each one chooses the
  thermocouple a heater channel's closed loop follows and Slice_RLHT refuses
  anything but 1 or 2. A caller using the old names now gets
  `CODE_INVALID_ARGUMENT`; rename the arguments. A value outside 1 to 2 is
  refused with `CODE_OUT_OF_RANGE` before a frame is sent. The descriptions
  say that Slice_RLHT refuses a change while that channel's heater runs in
  closed loop with a setpoint, and that two channels' heaters should not share
  one thermocouple. They also say that a refusal does not mean nothing changed:
  when the slice refuses one channel's change, it still applies the other
  channel's, and the call fails (`CODE_FAILED_PRECONDITION` for that
  `WRONG_MODE` refusal). Read `channel1_thermocouple` and
  `channel2_thermocouple` back to see what is in force. The wire frame is
  unchanged.
- CI conformance harness: anolis-protocol 1.8.0 -> 1.9.0, which gates
  `GetHealth`, fails a crash on `--config-schema` or `--check-host`, checks
  Hello/manifest level agreement at L1 and checks that `--check-config` rejects
  an invalid config.

### Added

- **RLHT signals `on1_ms`, `on2_ms`, `channel1_thermocouple` and
  `channel2_thermocouple`** (#222). They report each relay's on-time per
  control period (ms) and the thermocouple (1 or 2) each channel's
  closed loop follows, which GET_STATE already returned and the provider
  dropped. They come from the same GET_STATE read as the other RLHT signals,
  so polling them adds no bus traffic, and they are not in the default signal
  set. Read them back after `set_tc_select`, or after a slice reboot, to check
  which thermocouple each heater follows. A thermocouple selection outside 1
  to 2 (current Slice_RLHT firmware never reports one) carries
  `QUALITY_FAULT`, as an open-thermocouple temperature does (#109), but keeps
  its raw value, where the temperature is replaced with 0.0.

## [0.10.0] - 2026-10-27

0.10.0 is a minor release because an existing config behaves differently on
restart, which `docs/versioning.md` counts as breaking.

Upgrade notes for operators:

- **A provider start now turns every output off.** A provider restart,
  including one the runtime makes after a crash, used to leave relays, motor
  PWM and heater duty as last commanded. To keep a running process going
  across a restart, set `provider.outputs_on_startup: leave`, with the
  runtime's `safety.on_startup: leave`.
- **A nonzero motor command to a braked DCMT is now refused.** It used to be
  confirmed OK and move nothing. Release the brake with `set_brake` first.

### Changed

- **Startup drives every output to a safe value** (#195). After discovery,
  before the command watchdogs are armed and the provider reports ready, each
  DCMT is set to open loop at PWM 0/0 (brakes untouched) and each RLHT to
  setpoints 0/0, open loop and duty 0/0: the sequence the bioreactor's
  `safety.safe_state` hooks use. The same runs when a device comes back after
  I/O failures, such as a reboot, a power cut or a re-address. Each call is
  confirmed from GET_ACK like any setter call, and a step that fails does not
  stop the rest. Device health carries `safe_outputs`: `set`, `not set:
  <step: reason>` or `left`. A device whose outputs were not set reports
  `STATE_FAULT`, with the message `safe outputs not set: ...`, until a later
  attempt succeeds.

### Added

- **`provider.outputs_on_startup`** (`safe`, the default, or `leave`) chooses
  whether startup and recovery drive the outputs safe (#195).

### Fixed

- **A DCMT motor command is refused while that motor's brake is engaged**
  (#202). A nonzero `set_open_loop` PWM or `set_setpoint` target for a
  braked motor was confirmed OK and moved nothing. It is now refused with
  `CODE_FAILED_PRECONDITION`, naming the motor and `set_brake`. The provider
  reads the board's state before each nonzero motor command. A zero command
  is always sent, so safe states and mode hooks are unaffected, and so is a
  command whose state read fails.

## [0.9.3] - 2026-10-27

### Fixed

- **Armed board watchdogs are fed until the runtime's first call** (#190).
  Bread arms each board's command watchdog at the end of discovery, and
  nothing reached the boards again until the runtime's first read or call.
  That call waits for every other provider to start: about 4.8-4.9 s of a
  5000 ms timeout on the reference rig. Arming later would not help, because
  a board stays armed across a provider restart. From arming, bread now sends
  each armed device a `GET_WATCHDOG` read every quarter of its timeout, until
  that device's first `ReadSignals` or `Call`. The log then says how long the
  call took ("first call N ms after arming"). Feeding stops for every device
  30 s after arming, with a warning naming the devices still uncalled, so a
  runtime that never starts calling still lets the boards trip.

### CI

- Each Linux lane uploads its provider build as an artifact (#194); routine
  dependency maintenance.

### Docs

- Statements the source contradicted are corrected in the README and the
  build, troubleshooting and versioning docs (#196).

## [0.9.2] - 2026-10-26

### Fixed

- **The config schema offers `encoders` on DCMT devices only** (#184, #188).
  It declared `devices[].encoders` for every device type, and only the
  description said "DCMT only", so a client that renders the schema, such
  as the workbench, showed "Encoders fitted" on every RLHT row.
  `--config-schema` now forbids it on an RLHT (`devices.items.allOf`: if
  `type` is `rlht`, then `encoders: false`).

  A config with `encoders` on an RLHT still loads. The key never had an
  effect there, and workbench 0.20.0 and later wrote it on every new device
  row, so the loader drops it before validating and logs
  `[WARN] device '<id>': encoders applies to DCMT only and is ignored on an
  RLHT; remove it from the config`. A DCMT's `encoders` is untouched. The
  workbench stops writing it, and strips it from existing RLHT rows, in
  the release that vendors this schema (anolishq/anolis-workbench#640).

## [0.9.1] - 2026-10-25

### Fixed

- **`set_mode` advertises its modes as `allowed_values`** (#178, #186).
  RLHT and DCMT `set_mode` took a free string whose values were listed
  only in the argument's description, so no client could offer them as a
  choice, and anolis could not check a call against them. The modes are
  now `ArgSpec.allowed_values`, which anolis 0.1.53 publishes and enforces
  (anolishq/anolis#479):
  - RLHT: `closed_loop`, `open_loop`;
  - DCMT: `open_loop`, plus `closed_position` and `closed_speed` for each
    closed loop the capability flags advertise. With `encoders: false`,
    `open_loop` alone.

  The DCMT description is built from the same list: one that advertises a
  single closed loop now names only that one. The full and open-loop-only
  descriptions read as before. bread's own handling of `set_mode` is
  unchanged. Under a runtime that enforces `allowed_values`, a DCMT that
  advertises one closed loop has the other refused before bread sees it.

## [0.9.0] - 2026-10-25

### Added

- **`devices[].encoders`: a DCMT without encoders offers no closed-loop
  control** (#179, #182). DCMT firmware advertises closed-loop position,
  closed-loop speed and PID tuning whether or not encoders are fitted, so
  on a drive without them bread offered those functions and accepted a
  closed mode that drove on feedback nothing measured. The new per-device
  key defaults to `true`, so existing configs are unchanged. With
  `encoders: false` on a DCMT:
  - its functions are built without `CLOSED_LOOP_POSITION`,
    `CLOSED_LOOP_SPEED` and `PID_TUNING`, so `set_setpoint`,
    `set_pid_x1000` and `set_speed_pid_x1000` are left out, and
    `set_mode` describes `open_loop` only;
  - `set_mode` refuses `closed_position` and `closed_speed` with
    `CODE_INVALID_ARGUMENT` before any frame is sent;
  - the capability profile and its `caps_flags` tag still report what
    the firmware advertised.

  The key is in the config schema, and commented in
  `config/example.local.yaml`. It has no effect on RLHT.

## [0.8.1] - 2026-10-23

This fixes the boot half of #168. Devices that are missing at boot still
join only when the provider restarts. Joining without a restart is
stage 2 of anolishq/anolis-protocol#76. #168 stays open, and closes when
that lands.

### Changed

- **bread answers Hello before discovery** (#168,
  anolishq/anolis-protocol#76). Discovery moved into the SDK's `initialize`
  hook, which runs after Hello and before the WaitReady reply. With the
  backplane unpowered at boot, every probe waits out the bus, so discovery
  used to outlast the runtime's 2 s `hello_timeout_ms`, and the runtime
  failed to start until power returned (35 failed starts over about 5½
  minutes on 2026-10-19). Hello is now answered at once.
- **Discovery stops within the WaitReady budget.** No address is probed
  once WaitReady's `max_wait_ms_hint`, less a 3 s margin, has passed. The
  margin covers one probe already under way: 1.25–2 s per failed probe
  with the backplane unpowered (2026-10-19). An expected device left
  unprobed is reported missing as "not probed: the start-up budget was
  spent". With no hint, discovery is not limited.
- **Behaviour change: a start-up that throws leaves the provider up and not
  ready, instead of exiting.** A failed bus scan in scan mode, or a mock bus
  that won't open, used to exit 1 before serving ADPP. bread now serves,
  reports not ready with "start-up failed: <reason>" in readiness and
  health, and lists every configured device as missing with that reason,
  the same as an unmet host requirement. A config that doesn't load still
  exits 1.
- Builds against anolis-provider-sdk 0.4.0, which adds the `initialize`
  hook. Its anolis-protocol pin is unchanged at 1.6.0.

## [0.8.0] - 2026-10-20

### Changed

- **BREAKING:** RLHT and DCMT setter calls report what the device did
  with the frame, read from its CRUMBS acknowledgement (GET_ACK), not
  that the frame was written (#134). For a device whose probe reported
  CRUMBS 1600 or later, a call reads GET_ACK, sends, reads it again and
  returns:
  - OK when the device applied the command;
  - an error naming the reason when the firmware refused it, for
    example `RLHT SET command refused: ESTOP`: `CODE_FAILED_PRECONDITION`
    for ESTOP, WATCHDOG_TRIP and WRONG_MODE, `CODE_INVALID_ARGUMENT` for
    MALFORMED, UNDEFINED_VALUE and UNKNOWN_OP, `CODE_UNIMPLEMENTED` for
    NOT_BUILT;
  - `CODE_INTERNAL` when CRUMBS rejected it (no handler, or a type
    mismatch);
  - `CODE_UNAVAILABLE` when the device never counted it after 3 sends
    (a frame that did not arrive is sent again, as CRUMBS'
    `send_confirmed` does), or when GET_ACK cannot be read, in which case
    nothing is re-sent, since the frame may have landed.

  A call the firmware refused used to return OK. A safe-state hook
  refused while the e-stop line is held now reports `success: false`,
  and the ladder `safe_state_achieved: false`. A device on CRUMBS older
  than 1600 is written once and reported OK, as before. Device health
  gains a `set_confirmation` metric: `acknowledged`, `delivery_only` (no
  `*_CAP_REFUSES`: an applied GET_ACK means delivered) or `unconfirmed`.
  The provider's own watchdog arming (`watchdog.cpp`, at startup, on
  recovery and from the health re-arm) still writes without
  confirmation; the operator `clear_watchdog_trip` call is a setter and
  is confirmed.
- The release binaries are built on ubuntu-24.04 and ubuntu-24.04-arm
  again (#174), after #172 moved them to 26.04. They link libc and
  libstdc++ dynamically from the build runner, and the deployed Pi runs
  Debian 13 trixie (glibc 2.41); 0.7.2, built on 24.04, needs at most
  `GLIBC_2.38` and `GLIBCXX_3.4.32`.

## [0.7.2] - 2026-10-19

### Fixed

- GetHealth no longer queries the command watchdog of a device whose
  last bus operation failed (#166). On a held I2C power cut each query
  blocked about 1 s, so one health request with three armed devices
  spent about 3 s on writes that could not succeed, and together with
  the next request it outlasted the runtime's 5 s request timeout. The
  `watchdog_*` metrics are left out for that device, as they already
  were when the query failed; the next successful operation brings
  them back and re-arms the device as before.

## [0.7.1] - 2026-10-19

### Fixed

- A held I2C power cut no longer makes each failed read block for about
  4 s (#166). A bus operation that fails with the kernel adapter's
  `ETIMEDOUT` is not retried: each attempt blocks about 1 s in the
  kernel, so with the bench's `retry_count: 3` one failed read took
  about 4.1 s. Two of them back to back in one poll outlasted the
  runtime's 5 s request timeout, and the runtime restarted the
  provider. Every other failure is retried as before.

## [0.7.0] - 2026-10-19

### Fixed

- **BREAKING:** RLHT `set_periods_ms` advertises `period1_ms` and `period2_ms` as
  100-10000 ms, the range Slice_RLHT acts on, and refuses a period outside
  it with `CODE_OUT_OF_RANGE` before sending anything (#162). It used to
  accept 0-65535 ms, and the firmware silently clamped the value, so a call
  with 50 or 20000 succeeded and the board ran 100 or 10000. A call outside
  the range that used to succeed now fails.

### Changed

- Builds against bread-crumbs-contracts 0.9.0 (was 0.8.0). The
  `set_periods_ms` range comes from its `RLHT_PERIOD_MIN_MS` and
  `RLHT_PERIOD_MAX_MS`, 100 and 10000 as before. 0.9.0 changes no opcode,
  payload, module version or existing caps bit; it adds the refuse reasons
  and the `*_CAP_REFUSES` flags, which the provider does not read yet.

## [0.6.0] - 2026-10-18

### Changed

- **BREAKING: bread-crumbs-contracts 0.6.0 -> 0.8.0, DCMT module major 2
  (#147).** A DCMT reporting module major 1 is refused at probe
  (`incompatible_module_major`) and a configured one is reported missing.
  Ship this together with Slice_DCMT firmware reporting module version
  2.x (contracts `^0.7.0` or later; Slice_DCMT pins `^0.8.0`) and reflash
  every DCMT board in the same step. RLHT stays at module major 1 and
  needs no reflash. Contracts 0.8.0 changes no opcode, payload or module
  version relative to 0.7.0; it requires CRUMBS 0.16.0 and fails the
  build on a family opcode equal to a bread-common one.
- The probe gates on the module major only. A module minor older than the
  one this build expects is accepted (logged at info); optional features
  follow the caps flags. The `incompatible_module_minor` probe status is
  gone.
- **BREAKING: DCMT `set_pid_x10` (function 5) is now `set_pid_x1000`**, for
  the position loop only. Its six arguments are `kp1_x1000` ... `kd2_x1000`
  (uint64, 0-65535; gain = value / 1000, 0 to 65.535), so gains such as
  0.15 / 0.01 / 0.01 can be set; the `*_x10` arguments are refused. It
  sends the major 2 `SET_PID` payload, a loop selector and the u16 gains
  as given, packed by the contracts codec. RLHT `set_pid_x10` is unchanged.
- DCMT state is parsed at the major 2 length of 20 bytes.
- Builds against CRUMBS 0.16.0 (was 0.14.0). The provider does not use
  0.16.0's SET acknowledgement; peripherals on CRUMBS 1200 or newer are
  still accepted at probe.

### Added

- DCMT `set_speed_pid_x1000` (function 7): same arguments as
  `set_pid_x1000`, for the speed loop. Offered only when the firmware advertises
  closed-loop speed and PID tuning.
- `estop_count` signal (uint64): hardware e-stop presses since boot,
  wrapping at 255. Always on DCMT; on RLHT only when the firmware
  advertises the e-stop count caps bit. An RLHT that advertises the bit
  but sends the 19-byte GET_STATE reply is refused (`CODE_INTERNAL`,
  counted as a rejection) instead of reporting `estop_count` 0. An RLHT
  without the bit is served at 19 bytes and has no `estop_count` signal.

### Fixed

- `docs/build.md` asks for CMake 4.2 and Visual Studio 2026 for the
  Windows presets, which use the `Visual Studio 18 2026` generator; the
  CMake 3.20 and Visual Studio 2022 it named could not configure them.
  (#159)

## [0.5.2] - 2026-10-16

### Added

- Device health reports `module_version`, the contract module version
  (`major.minor.patch`) the device returned in its probe version reply
  (#126). A config-seeded (mock) device has no such reply, so the metric
  is absent there rather than filled from this build's expected version.
  This is the bread-crumbs-contracts module version, not a firmware
  revision: DCMT builds with different firmware all report 1.0.0. The
  SDK-reserved `firmware_version` waits for Slice firmware that reports a
  real revision.

### Changed

- `discovery.mode` now declares `manual` as its default in `--config-schema`,
  and `ProviderConfig` defaults to `DiscoveryMode::Manual` to match (#128).
  The key stays required. Before, the schema declared no default and the
  struct defaulted to `scan`, which write-probes 0x08-0x77 on a shared bus.

### Fixed

- A device configured to arm its command watchdog is re-armed when a health
  read reports it disarmed and not tripped (#148). A reboot between two
  polls fails no operation, so the recovery re-arm never ran and the device
  stayed disarmed. A tripped device is not re-armed, because on firmware
  without `CLEAR_WATCHDOG_TRIP` a `SET_WATCHDOG` clears the trip. The health
  read that saw the disarm still reports `watchdog_armed=false`.
- The re-arm warning says the device "reports disarmed (reboot or local
  WDOG=0, trip_count=0)" (#151): a local `WDOG=0` on the slice serial
  console disarms it too. With a nonzero `trip_count` it says "local WDOG=0:
  trip_count=N rules out a reboot", since a reboot resets the count. A
  local `WDOG=0` is undone on the next health read; set
  `command_watchdog_ms: 0` (or leave it out) to keep a device disarmed.
- An incremental build after a dependency pin bump now recompiles the
  translation units that include its headers (#153). FetchContent
  extracts with `DOWNLOAD_EXTRACT_TIMESTAMP FALSE`, so the headers carry
  the extraction time instead of the archive's older mtimes.
- The README, CONTRIBUTING and `docs/` describe the build as it runs:
  CRUMBS, bread-crumbs-contracts and anolis-provider-sdk are fetched at
  configure time as pinned release tarballs, so no sibling clones are
  needed, and the `anolis-protocol` pin comes through the SDK. (#144)

## [0.5.1] - 2026-10-13

### Removed

- The `linux-wire` dependency and the `LINUX_WIRE_DIR` override (#119).
  CRUMBS is now built with `CRUMBS_ENABLE_LINUX_HAL` off on every platform:
  raw I2C has gone through the SDK's Linux I2C bus since the shared I2C seam,
  and only the portable CRUMBS codec is used.

### Fixed

- A watchdog status reply with the wrong opcode or an unparsable payload is
  now counted in `io_rejected` (#137); before, it was counted only in
  `io_ok`, so the health surface showed a clean device.

## [0.5.0] - 2026-10-09

### Added

- `--check-host <config>` (executable profile v1 §6, anolishq/anolis#318):
  prints what the config needs from the host as a JSON envelope and exits 0
  (nothing unmet), 1 (something unmet) or 2 (invalid config). A `mock://` bus
  needs nothing; a real bus is checked for `i2c.bus_present`, `i2c.bus_access`
  (as the user running the check; `unknown` under root) and, with
  `hardware.max_bus_hz` set, `i2c.bus_clock` against the device tree's
  configured clock. Checks come from anolis-provider-sdk 0.3.0. (#136)
- `hardware.max_bus_hz` (optional): the highest I2C clock the devices tolerate
  on this machine. Unset skips the clock check.

### Changed

- **Startup no longer exits when the host cannot serve the bus.** The host
  checks run first; with one unmet, or the bus failing to open, the provider
  stays up with no devices and reports why: in the log, in WaitReady
  diagnostics (`ready=false`, `host_check`, `host_unmet`), in provider health
  (`DEGRADED` with the message), and on every configured device as missing.
  Before, a missing bus exited 1 and the runtime crash-looped. The startup log
  says `serving, not ready (...)` in that case instead of `ready (...)`.
- **Ownership is published as an opaque claim.** Each device carries
  `anolis.claim` = `i2c:<bus_path>:0x<aa>` (the SDK's canonical key) in place
  of the `hw.bus_path` / `hw.i2c_address` tags and the plain `bus_path` /
  `i2c_address` duplicates. Requires an anolis runtime that checks claims;
  an older runtime skips these devices' ownership check.
- anolis-provider-sdk 0.2.0 -> 0.3.0. The SDK no longer sets the kernel's
  adapter-wide `I2C_TIMEOUT` / `I2C_RETRIES`, which bread's `timeout_ms` used to
  set for every process on the bus. `hardware.timeout_ms` keeps its other use,
  the CRUMBS reply deadline, and its schema title says so.
- CI conformance harness: anolis-protocol 1.6.0 -> 1.8.0, which adds the
  `--check-host` envelope check.

### Fixed

- `docs/troubleshooting.md` quoted a bus-open error the provider never
  printed; the section now shows the real messages and the new behaviour.
  (#135)

## [0.4.0] - 2026-10-05

### Added

- `clear_watchdog_trip` device function (feastorg/Slice_DCMT#26): sends
  `BREAD_OP_CLEAR_WATCHDOG_TRIP` (0x7C, empty payload) to release a latched
  command-watchdog trip. CATEGORY_CONFIG, no arguments; function id 7 on RLHT
  and 6 on DCMT. Offered only on devices that advertise both
  `*_CAP_CMD_WATCHDOG` and `*_CAP_CLEAR_WATCHDOG_TRIP`; on firmware without
  the latch nothing changes and the function is absent.
  - Operator procedure: release the software e-stop and put the runtime in
    MANUAL first. The runtime refuses CONFIG calls while the e-stop latch is
    engaged, blocks manual calls in AUTO and blocks everything in IDLE.
  - A clear resumes nothing. While tripped, both boards ignore actuating
    commands, and a DCMT trip engages both brakes. After the clear, command
    the device again; on DCMT start with `set_brake(false, false)`.
  - Never call it from a behaviour tree or a mode-transition hook. The
    runtime does not enforce `allowed_modes`, so this is a rule the provider
    documents, not one the runtime enforces.

### Changed

- Dependency floor: CRUMBS 0.14.0, linux-wire 0.1.3 and
  bread-crumbs-contracts 0.6.0, taken together (from CRUMBS 0.12.5,
  linux-wire 0.1.2 and contracts 0.4.5).
- On latching firmware (`*_CAP_CLEAR_WATCHDOG_TRIP` advertised), a watchdog
  trip is cleared only by an explicit operator action, the
  `clear_watchdog_trip` call. The provider never sends the clear on its own:
  not at startup, not on address recovery, not when re-arming. Startup and
  recovery still arm with `SET_WATCHDOG`, which there re-arms without
  releasing the trip. On firmware with `*_CAP_CMD_WATCHDOG` but without the
  latch, behaviour is unchanged: the startup and recovery `SET_WATCHDOG`, and
  any other command frame, still clear a trip.
- The mock bus models latching firmware: the seeded DCMT advertises
  `DCMT_CAP_CLEAR_WATCHDOG_TRIP` (so mock `dcmt0` offers the function), and
  the canned bus keeps a trip through `SET_WATCHDOG`, clears it on an empty
  `CLEAR_WATCHDOG_TRIP`, and rejects one with a payload, leaving the trip
  set.

## [0.3.9] - 2026-10-05

### Added

- `io_rejected` per-device health metric (#129): replies the transport delivered
  intact but the adapter could not use — wrong type or opcode for the request,
  or an unparsable payload. Previously these counted as `io_ok`, so a device
  whose every read the runtime saw fail reported `io_failed = 0`. Kept apart
  from `io_failed` on purpose: "the bus did not answer" and "the bus answered
  with the wrong frame" are different faults, and the runtime's device-loss
  classification depends on the distinction.

## [0.3.8] - 2026-08-01

### Added

- `--config-schema` (#122, executable profile v1 §2): prints the provider's
  config JSON Schema in the versioned envelope, emitted from the SDK v0.2.0
  declare-once toolkit. The SAME declaration now drives `--check-config`
  validation (all errors reported at once, with dotted paths) and typed value
  extraction — the advertised schema and the enforced validation cannot drift.
  Titles/defaults/placeholders carry the form-authoring knowledge the
  workbench previously hardcoded (anolis-workbench#270).

### Changed

- Config validation is schema-honest and STRICTER in corners the old
  hand-written parser let through (all shipped configs unaffected): quoted
  numerics (`timeout_ms: "300"`) and stoi trailing junk (`5abc`) are type
  errors; plain non-string scalars against string fields (`bus_path: 123`,
  `label: 5`, `id: 0x5`) are type errors; quoted decimal addresses (`"97"`)
  are rejected (strict `0xNN` string form); `mode: scan` with ANY `addresses`
  node (empty, null, or scalar included) is rejected; duplicated map keys are
  rejected outright; integer fields carry explicit int32/u16 bounds. Two
  loosenings that change accepted values: plain octal addresses (`0o141`) now
  parse correctly instead of being misread as base-10 and rejected, and
  generic integer fields honor `0x`/`0o` forms (`command_watchdog_ms: 0x10`
  was silently 0 under stoi truncation — the watchdog never armed; it is 16
  now).

## [0.3.7] - 2026-07-22

### Changed

- Mock mode now runs through the bus. The former `MockTransport` (which
  synthesized finished `RawFrame`s above the codec, so mock never ran
  `crumbs_frame_length` / `crumbs_decode_message`) is replaced by a
  `CrumbsCannedBus` that answers the CRUMBS wire protocol in real, CRC'd,
  `0xFF`-padded bytes below the codec. `CrumbsTransport::read` now runs the real
  trim + exact-length decode on the mock path — closing the mock blind spot
  behind #97 (a dependency contract tightening that broke every live read while
  mock CI stayed green). `MockTransport` is deleted; mock and hardware run the
  identical `CrumbsTransport`. The RLHT/DCMT/watchdog reply payloads are
  unchanged, so mock values are the same. (anolis-provider-sdk#19, #118)

### Added

- Always-on fault injection in mock: a fault spec on the `mock://` query wraps
  the canned bus in the SDK `FaultInjectingI2cBus`, so tests drive real wire
  faults over the real decode path — e.g. an injected corruption now makes the
  decode fail (`DecodeFailed`) instead of silently passing, the exact #97 class
  of regression, now caught in CI. (#118)

## [0.3.6] - 2026-07-22

### Changed

- Migrated the real I2C transport onto the shared bus seam in
  `anolis-provider-sdk` 0.1.4 (`anolis::provider_sdk_i2c`). The former
  `LinuxTransport` is replaced by `CrumbsTransport`, which runs raw I2C over
  the shared `LinuxI2cBus` while keeping CRUMBS framing and scan in the
  provider (driven through the CRUMBS controller helpers over `I2cBus`-backed
  callbacks). `send` = `crumbs_encode_message` + `bus.write`; `read` =
  `bus.read` + `crumbs_frame_length` + `crumbs_decode_message` (the
  exact-length trim/decode — the bread#97 surface — unchanged); `scan` =
  `crumbs_controller_scan_for_crumbs_with_types`. `Session`, the device
  adapters, the watchdog/recovery path, and the op-level io counters are
  unchanged. (anolishq/anolis-provider-sdk#19)
- Behaviour: adopting `LinuxI2cBus` makes `hardware.timeout_ms` real (the
  previous linux-wire timeout was a no-op) and turns the reply read into a
  deadline-bounded poll. Scan probes use the short reply-staging window
  (`query_delay_us`) so full-range discovery stays fast; live reads honour the
  request timeout, and `I2C_TIMEOUT` / `I2C_RETRIES=0` are now applied.

## [0.3.5] - 2026-07-17

### Added

- Firmware command-watchdog support (#112, feastorg/Slice_DCMT#6): new
  per-device config `devices[].command_watchdog_ms` (0/absent = never arm)
  arms the slice's bus-liveness watchdog at startup via
  `BREAD_OP_SET_WATCHDOG`, gated on the probed `CMD_WATCHDOG` capability
  flag so old firmware never sees the opcode. The session now flags
  failure→success transitions per address (`Session::take_recovery`), and
  the provider re-arms on device recovery — covering e-stop wirings that
  power-cycle the backplane, where the board reboots disarmed.
  `device_health()` reports `watchdog_armed` / `watchdog_timeout_ms` /
  `watchdog_tripped` / `watchdog_trip_count` from a live
  `BREAD_OP_GET_WATCHDOG` query beside the io counters. Mock transport
  simulates arming state; contracts pin bumped to 0.4.5.

## [0.3.4] - 2026-07-15

### Fixed

- RLHT sentinel temperatures no longer surface as fabricated readings (#109).
  The firmware sends `BREAD_INVALID_I16` for an open thermocouple, and the
  adapter divided the sentinel into **-3276.8 °C with quality OK** on
  `t1_c`/`t2_c` (and sentinel setpoints alike). Sentinel-eligible deci-C
  signals now emit `QUALITY_FAULT` with a placeholder `0.0`, so consumers
  keyed on the quality field never act on a fabricated temperature.

## [0.3.3] - 2026-07-14

### Fixed

- Startup probes re-issue the SET_REPLY round-trip (up to 3 times) when a
  device serves a reply for a different opcode (#103). A stale staged reply
  is an expected transient after an ungracefully interrupted master — its
  dying poll leaves `requested_opcode` staged on the peripheral — and
  previously excluded the device from inventory until the next restart.
  Observed twice on the #138 bench with a different victim each restart.

### Added

- Real per-device health (#87): `DeviceHealth.last_seen` is now the wall-clock
  time of the last successful CRUMBS operation against the device's address
  (probes included), and three new per-device metrics expose the session's
  cumulative I/O counters — `io_ok`, `io_failed`, and `io_retried_attempts`.
  The retry counter records every attempt beyond an operation's first, so
  intermittent bus trouble that the retry policy masks stays visible in health
  output instead of silently disappearing (the mechanism that hid a ~30%
  per-transaction failure rate for weeks, see feastorg/Slice_DCMT#3).
- Missing-expected devices whose configured address was probed and failed now
  carry the probe failure into health output (#104): the readiness
  `failed_devices` reason and a `missing_detail` health metric report WHY the
  device is absent (e.g. `probe failed (version_read_failed): unexpected
  opcode in version reply: 0x80`) instead of the generic "not found during
  startup".

### Changed

- `last_seen` is no longer fabricated: devices with no successful contact yet
  (including missing-expected devices) leave it unset, replacing the previous
  provider-start-time constant stamped on every device.

## [0.3.2] - 2026-07-14

### Changed

- Bumped dependency pins: CRUMBS `0.12.4` → `0.12.5` (upstream fix for
  feastorg/CRUMBS#15 — host read paths now trim padded reads before the
  exact-length decode) and bread-crumbs-contracts `0.4.3` → `0.4.4`
  (new `dcmt_parse_state_payload` / `rlht_parse_state_payload`).
- `LinuxTransport::read` now trims padded reads with CRUMBS'
  `crumbs_frame_length()`; the local `crumbs_reply_frame_length` workaround
  from 0.3.1 and its hand-rolled frame geometry are deleted.
- DCMT and RLHT adapters parse GET_STATE payloads through the contracts'
  new parsers instead of hand-rolled per-field extraction; wire layout
  knowledge now lives only in bread-crumbs-contracts. The RLHT parser
  requires the full 19-byte payload (previously bytes 18+ were ignored),
  matching what the firmware has always sent.
- Frame-header validation failures on the read path (garbage or truncated
  headers, e.g. an all-`0xFF` read from a silent device) are now uniformly
  classified `read_failed`; previously an out-of-range declared payload
  length surfaced as `decode_failed`. CRC mismatches remain `decode_failed`.

### Removed

- Removed the unused `LinuxTransport::bind_device()` bridge. The contracts'
  `_get_*` round-trip helpers are deliberately not used by this provider —
  they hardcode the query delay and carry no locking or retry, which
  `Session` provides.

## [0.3.1] - 2026-07-13

### Fixed

- **Regression since 0.2.9 — live CRUMBS reads stopped decoding on Linux.** Every
  hardware read failed as `code=read_failed native_code=-1 "failed to decode
  CRUMBS reply"`, no device entered the inventory, and the runtime aborted with
  `No devices could be registered from provider bread0`.

  `LinuxTransport::read` has always handed `crumbs_decode_message()` the *raw read
  length*. On Linux that is the buffer size, not the frame size: an I2C controller
  must request a fixed byte count up front, a CRUMBS peripheral writes only its
  actual frame (`Wire.write(frame, frame_len)`), and the bus then floats high — so
  the tail of the read is `0xFF` padding.

  CRUMBS `v0.12.2` tolerated that: its decoder ignored trailing bytes and decoded
  the prefix, so live reads worked. **CRUMBS `v0.12.4` (2026-06-10) tightened
  `crumbs_decode_message()` to enforce the documented exact-frame-length contract
  — trailing bytes now return `-1`.** bread `0.2.9` (2026-06-11) bumped the CRUMBS
  pin `v0.12.2 → v0.12.4`, and live reads have failed ever since. The transport was
  always violating the contract; 0.12.4 began enforcing it.

  The read is now trimmed to the frame length its header declares before decoding.
  The CRC is still validated, over the trimmed span. The computation is extracted
  as `crumbs_reply_frame_length()` so it is unit-testable without a live bus.

  CI did not catch the regression because every automated surface uses `mock://`,
  which returns exact frames with no bus padding — only real Linux i2c-dev
  reproduces it. Caught on a Raspberry Pi against live Slice_RLHT / Slice_DCMT
  boards (anolishq/anolis#138).

## [0.3.0] - 2026-07-04

### Added

- **Migrated onto `anolis-provider-sdk`.** The provider now builds on the shared
  SDK's `ProviderRuntime` + run-loop and device-model framework rather than a
  private copy, pinned to SDK v0.1.2. (#86, #88, #89)
- **Per-device health metrics + `last_seen`** — health enrichment surfaced per
  device (SDK#9). (#88)
- **Mock bus backend** — live mock-mode reads and calls without hardware, for
  bench/CI. (#81)
- Genuine `init_time_ms` reported in `WaitReady`; the prior waiver is dropped.
  (#78)
- Curated default signal set (#54); `CallResponse.results` populated (#53);
  `min_timestamp` honored best-effort on reads (#56).

### Changed

- Device-model refactors toward the SDK: `DeviceType` moved into the devices
  layer; `DeviceAdapter` descriptor + guarded `adapter_for` switch; C++20
  `std::format` adopted for diagnostics.

### Fixed

- `Device.provider_name` now matches the value declared in Hello. (#55)

### CI

- Native arm64 unit-test lane; TSAN + Valgrind parity with ezo; clang-tidy diff
  gate promoted to blocking; pinned clang-format / clang-tools; routine
  dependency maintenance.

## [0.2.11] - 2026-06-22

### Added

- **ADPP conformance level 2.** Declare `conformance_level = 2` in
  `config/conformance.toml` (one waiver retained: `init_time_ms`, tracked in
  #45). The provider satisfies the L2 clauses of the ADPP semantics:
  - Reject a non-Hello request received before a successful Hello with
    `CODE_FAILED_PRECONDITION` (§3.2).
  - Enforce declared numeric bounds as `CODE_OUT_OF_RANGE` and reject non-finite
    doubles (`NaN`/`±Inf`) with `CODE_INVALID_ARGUMENT` (§8.3).

### Changed

- Validate and encode a `Call`'s arguments before touching the hardware session,
  so argument errors surface as `INVALID_ARGUMENT` / `OUT_OF_RANGE` regardless of
  whether a hardware session is available (§8.3). Each adapter's `call()` is split
  into `build_frame()` + `transmit()`.

### CI

- Add the ADPP `provider.conformance` lane: run the pinned
  `anolis-adpp-conformance` harness against the built binary using the
  provider-owned `config/conformance.toml` manifest.
- Add a keyless dependency/CVE scan (`cve-bin-tool`) lane.
- Routine dependency maintenance: refresh pinned GitHub Actions to the current
  org-tracked revisions.

## [0.2.10] - 2026-06-16

### Changed

- Bump the vcpkg baseline to the vcpkg `2026.06.01` release: protobuf
  `5.29.5` → `6.33.4`, grpc `1.71.0` → `1.76.0`, abseil and the rest refreshed.
  No source changes required.

### CI

- Fix Windows build on the VS 2026 runner image. The hosted `windows-2025`
  image moved from Visual Studio 2022 to VS 2026, breaking the hardcoded
  `Visual Studio 17 2022` generator at CMake `project()`. Update the
  `base-windows-msvc` preset generator to `Visual Studio 18 2026`. The plain
  `x64-windows` triplet inherits the image's default toolset (`v145`), so no
  triplet/toolset change is required.
- Centralize the vcpkg pin: the shared `setup-vcpkg` action now derives the
  vcpkg commit from `vcpkg-configuration.json`, so the per-workflow
  `VCPKG_COMMIT` env was removed.

## [0.2.9] - 2026-06-11

### Fixed

- Decode DCMT telemetry from the fixed-layout `bread-crumbs-contracts` state
  payload and map mode-specific fields onto the stable ADPP motor target/value
  signals.

### Changed

- Bump provider metadata to `0.2.9`.
- Bump `CRUMBS` FetchContent pin from `v0.12.2` to `v0.12.4`.
- Bump `bread-crumbs-contracts` FetchContent pin from `v0.4.2` to `v0.4.3`.

### CI

- Add CI OK aggregator gate: removed `paths-ignore`, added `dorny/paths-filter`
  to detect code-vs-docs changes, gated all jobs behind the filter, and added a
  final `ok` job as the sole required status check for `main` branch protection.

## [0.2.7] - 2026-04-24

### Changed

- Updated `anolis-protocol` dependency from v1.1.4 to v1.2.0. The new release
  adds `optional` presence to `ArgSpec` bounds fields, enabling zero-valued
  bounds and fixing one-sided bound enforcement in the runtime. No source
  changes required in this provider — all existing `set_min_*()` / `set_max_*()`
  calls are unaffected.

## [0.2.6] - 2026-04-24

### Build

- Added `triplets/x64-linux-static.cmake` and wired it into the
  `ci-linux-release` preset (`VCPKG_TARGET_TRIPLET=x64-linux-static`,
  `VCPKG_OVERLAY_TRIPLETS`). The released Linux binary now statically links
  all vcpkg dependencies (protobuf, yaml-cpp, openssl) and is self-contained
  on any glibc Linux system without requiring vcpkg to be installed.

## [0.2.5] - 2026-04-24

### Fixed

- Remove unused `parse_bool_value()` from `provider_config.cpp` (was
  triggering `-Werror=unused-function` on Linux after `require_live_session`
  was removed in v0.2.4).
- `shell_test.cpp`: update `provider_name` expectation to `"bread-ci-test"`
  to match `config/ci.test.yaml`.
- CI (`ci.yml`): align `no-hardware-linux` job with release workflow — check
  out CRUMBS, bread-crumbs-contracts, and linux-wire as sibling repos instead
  of installing from tarballs; removes explicit `-DCMAKE_PREFIX_PATH` override.

## [0.2.4] - 2026-04-24

### Changed

- Replaced compile-time `ANOLIS_PROVIDER_BREAD_ENABLE_HARDWARE` flag with runtime
  gating via `bus_path` prefix. `bus_path: mock://...` produces a config-seeded
  inventory without requiring any hardware; any other path opens a live CRUMBS
  session. This aligns bread with the ezo provider pattern: one binary per
  platform, behavior determined by config at runtime.
- Removed `hardware.require_live_session` config field. The same intent is now
  expressed by using a real bus path (e.g. `/dev/i2c-1`) — if the bus cannot be
  opened, startup throws. Configs with `require_live_session` will be rejected
  at load time as an unknown key.
- Added `config/ci.test.yaml` with `bus_path: mock://ci-test` for CI and dev
  testing without hardware.
- `linux-wire` is now always compiled into the provider on Linux (no flag required).
  `set(BUILD_SHARED_LIBS OFF)` added before the linux-wire subdirectory to ensure
  a static archive regardless of the parent CMake context.
- Removed `dev-linux-hardware-debug`, `dev-linux-hardware-release`, and
  `ci-linux-hardware-release` presets (superseded by `dev-debug`, `dev-release`,
  and `ci-linux-release` which now always include hardware capability on Linux).
- Renamed hidden `linux-hardware-base` preset to `linux-base`.

### CI

- Release workflow: added linux-wire checkout (`feastorg/linux-wire@v0.1.2`).
- Release workflow: removed explicit `-DCRUMBS_DIR` / `-DBREAD_CONTRACTS_DIR`
  cmake overrides; these are now set by the `linux-base` preset via
  `${sourceDir}/../CRUMBS` and `${sourceDir}/../bread-crumbs-contracts`.

## [0.2.3] - 2026-04-23

### CI

- Fixed release workflow: pass `CRUMBS_DIR` and `BREAD_CONTRACTS_DIR` to cmake
  configure so checked-out sources are used as `add_subdirectory` trees instead
  of requiring an installed package (resolves `find_package(crumbs)` failure).

## [0.2.2] - 2026-04-23

### Changed

- Bump `anolis-protocol` FetchContent pin from `v1.1.3` to `v1.1.4`.
- Reverted `ci-linux-release` preset: `CRUMBS_DIR` / `BREAD_CONTRACTS_DIR` variables
  removed; build now uses installed packages via `find_package`.

### CI

- Version-sync check wired: `version-locations.txt` added tracking `CMakeLists.txt`
  and `vcpkg.json`; CI calls reusable `version-sync` workflow from `anolishq/.github`.
- `vcpkg.json` version aligned to `0.2.0` (was stale at `0.1.0`).
- `.anpkg` added to `.gitignore`.

### Docs

- Build setup guide updated: sibling-checkout pattern replaced with artifact-first
  description.

## [0.2.1] - 2026-04-21

### CI

- Fix `ci-linux-release` preset to pass `CRUMBS_DIR` and `BREAD_CONTRACTS_DIR`
  to the CMake configure step.

> **Note:** the `v0.2.1` tag was applied to a CI-only commit; version strings in
> source remained at `0.2.0`. This entry is recorded for completeness.

## [0.2.0] - 2026-04-21

### Changed

- Switch `anolis-protocol` dependency from git submodule to FetchContent, pinned at `v1.0.0` then bumped to `v1.1.3`.
- Cut `CRUMBS` and `bread-crumbs-contracts` dependencies to `find_package`; packages located via `CRUMBS_DIR` / `BREAD_CONTRACTS_DIR` CMake variables — removes the submodule requirement.
- Remove stale `ANOLIS_PROTOCOL_DIR` variable from `CMakePresets.json`.

### CI

- Pin org reusable workflow refs from `@main` to `@v1`.
- Add metrics collection to release workflow; `metrics.json` uploaded as release asset on each `v*` tag.

## [0.1.0] - 2026-04-20

First tagged release. The BREAD provider was developed in full before tagging; this
entry summarizes the meaningful work that landed prior to `v0.1.0`.

### Added

- Full ADPP v1 device provider implementation over gRPC: `Handshake`, `Health`,
  `ListDevices`, `DescribeDevice`, `ReadDevice`, `CallDevice`, `StreamTelemetry`.
- RLHT (Relay/Heater) hardware adapter: full session lifecycle, capability surface,
  health telemetry, and I2C-backed read/call dispatch via CRUMBS.
- DCMT (DC Motor) hardware adapter: full session lifecycle, PWM range enforcement
  (`[-255, 255]`), capability arg min/max metadata, and I2C-backed dispatch.
- `hardware.require_live_session` fail-fast guard: config-gated check that aborts
  startup when hardware session cannot be established, with supporting tests and
  troubleshooting docs.
- Session error mapping to canonical ADPP status codes.
- Health hardening: degraded state tracking, timeout tests; 87/87 tests passing
  at first release.
- Canonical `hw.bus_path` / `hw.i2c_address` descriptor tag emission on
  `DescribeDevice`, with inventory test coverage.
- C++ unit tests via GoogleTest (vcpkg) with CTest integration.
- Warnings-as-errors enforced on `ci-linux-release` preset (no-hardware lane).
- CI: Linux no-hardware lane and Windows no-hardware lane; hardware lane deferred
  pending lab CI infrastructure.
- Release workflow: on `v*` tag, builds `ci-linux-release` (no hardware), packages
  binary + source tarball + `manifest.json` + `SHA256SUMS`. Hardware lane excluded
  from automated release per `TODO.md`.

### Changed

- Migrated protocol source from `external/anolis` to `external/anolis-protocol`
  submodule.
- Wrapper scripts removed; all build/test commands use CMake/CTest presets directly.
- DCMT PWM bounds aligned with Nano hardware limits; bioreactor automation defaults
  updated accordingly.
- CI dependency checkouts pinned to immutable release tags: CRUMBS `v0.12.2`,
  `bread-crumbs-contracts` `v0.4.2`.
- Org renamed from `FEASTorg` to `anolishq` throughout.
- License changed to AGPL-3.0.

### Fixed

- GCC warnings resolved in Linux build prior to enabling warnings-as-errors.
- Hardcoded `x64-linux` triplet removed from CMake presets (was blocking
  cross-preset portability).
