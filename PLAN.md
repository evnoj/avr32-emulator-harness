# Teletype test harness plan

Goal: let coding agents test firmware changes end-to-end without flashing hardware.
An agent can boot an emulated teletype, type on its keyboard, turn its knobs, send
triggers, and observe the screen, CV outputs, TR outputs and i2c traffic.

## Approach

The firmware (`src/`, `module/`, and the logic parts of `libavr32/`) is compiled natively
for Linux against a mock of the AVR32 hardware layer. The mock is vendored from
[monome-rack](https://github.com/Dewb/monome-rack) (`firmware/mock_hardware`, GPL-2) and
modified. No firmware source changes are required.

Instruction-level AVR32 emulation was rejected: the only maintained AVR32 QEMU fork has no
UC3B peripheral models and is not cycle accurate. VCV Rack was rejected as a host: it adds a
GUI and real-time scheduling, which make tests slow and non-deterministic, and the firmware
doesn't depend on it.

Everything runs inside a lima VM for isolation and portability.

## Components

- `harness/emu/` — `tt-emu`, the C emulator. One process emulates one teletype.
  - Speaks a line-based command protocol on stdin, JSON-lines responses on stdout.
  - Time is fully virtual and only advances when commanded. Each virtual millisecond fires
    the 1ms timer interrupt, then drains the event queue. Results are deterministic.
  - Keyboard input is injected as raw 8-byte USB HID reports through the firmware's own
    HID polling path (`handler_HidTimer`), so key handling (e.g. CapsLock-as-Ctrl) is real.
  - Inputs: HID reports, TR 1-8 in (both edges), IN and PARAM, front button, i2c follower
    responses.
  - Outputs: 128x64 4-bit framebuffer, screen text decoded by matching font glyphs, CV/TR
    change logs with virtual timestamps, i2c leader transmit log.
  - Persistence: scenes loaded into flash slots in the text scene format before boot; scene
    export; raw NVRAM snapshot/restore.
  - Introspection: mode, scene variables, event queue drops.
- `harness/lima/tt-harness.yaml` — the VM template (Ubuntu 24.04, vz). The repo root is
  mounted at the same path so git worktrees resolve. Builds go out of tree inside the VM,
  one build dir per worktree.
- `harness/src/daemon.ts` — `ttd`, a session daemon running in the VM. Builds the emulator
  for a worktree on request, manages emulator processes (sessions), and serves JSON-RPC on a
  unix socket that lima forwards to the host. Sessions persist between calls, so a CLI-driven
  agent can act and observe step by step.
- `harness/src/` client library (TypeScript, compiled to JS + `.d.ts` in `harness/dist/`).
  Manages the VM, connects to the daemon, and offers a high level API: typing text, key
  chords, advancing time, reading CV in volts, decoding the screen, writing PNGs.
- `harness/src/cli.ts` — `tt-harness` CLI over the client library. `--json` output for agents.
- `harness/tests/` — example end-to-end tests using `node:test`, which double as the
  harness's own regression suite.

## Performance (secondary)

1. Deterministic instruction counts of the native build under callgrind, per firmware entry
   point (scripts, event handlers, screen refresh), compared against a baseline worktree.
   A relative regression signal; not AVR32 timing.
2. Later: AVR32 build metrics (flash/RAM use, per-function size, stack frames) using the
   `dewb/monome-build` toolchain container in the VM.

## Fidelity gaps

- Interrupt-context work (CV slew/DAC timer, grid fader timer, MIDI script timer) never
  preempts main-loop code, and code takes zero virtual time. Races and CPU overload are not
  visible. A "timed mode" using instruction-count driven preemption is a possible future
  addition.
- Native build is 64-bit little-endian; AVR32 is 32-bit big-endian and built with
  `-fshort-enums`. NVRAM images aren't interchangeable with hardware.
- Not emulated: USB disk mode, boot delay, analog noise. Grid and MIDI are deferred.

## Phases

1. Emulator builds and runs in the VM, driven over its stdio protocol. (done)
2. Screen decoding, CV/TR logs, HID injection, determinism. (done)
3. Lima template, daemon, socket forwarding. (done)
4. TS client, CLI, e2e example tests, docs for agents. (done)
5. Performance layer 1. (done)
6. Later: grid, MIDI, performance layer 2, timed mode.
