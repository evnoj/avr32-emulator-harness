# Plan

Goal: let coding agents test firmware changes end-to-end without flashing hardware.
The target modules are the libavr32 based monome modules teletype and ansible, with
room for more.

## Approach

Each module's firmware (its sources and the logic parts of `libavr32/`) is compiled
natively for Linux against a mock of the AVR32 hardware layer. The mock is derived
from [monome-rack](https://github.com/Dewb/monome-rack) (GPL-2). Firmware sources
are not modified. Everything runs in a lima VM for isolation and portability.

A second backend, `avr32emu/`, runs the firmware's real AVR32 build in an
instruction-level emulator of the AT32UC3B0512 written for this harness. It is
slower (about half real time) but faithful: real init time, tick rate, poll
phases, interrupt preemption and CPU exceptions. The native backend is for fast
iteration, the AVR32 one for confirmation and for the bugs only it shows
(`avr32emu/BUGS.md`).

Alternatives that were rejected:

- **QEMU for AVR32:** the only maintained fork has no UC3B peripheral models and
  isn't cycle accurate, which is why `avr32emu/` was written instead.
- **VCV Rack as the host:** it adds a GUI and real-time scheduling, which make tests
  slow and non-deterministic. The firmware doesn't depend on it.

## Components

- **Emulator (`emu/`).** A shared core plus one directory per module.
  - The firmware's own `main()` runs on a coroutine stack. Time is virtual.
  - Grid and arc are virtual mext devices under libavr32's `monome.c`.
  - An i2c bus connects emulators in a rack.
- **VM (`lima/avr32-harness.yaml`).** Repo roots are mounted at their host paths.
- **AVR32 emulator (`avr32emu/`).** Runs `module/teletype.elf` / `src/ansible.elf`
  (built by the firmware's toolchain container, `avr32-harness firmware`). Same
  protocol as `emu/`.
- **Daemon (`src/daemon.ts`).** Runs in the VM. It builds emulators per worktree,
  module and backend, manages sessions and racks, and serves JSON-RPC on a unix
  socket that lima forwards to the host.
- **TypeScript client library (`src/`).** `Harness`, `Session`, `TeletypeSession`,
  `AnsibleSession` and `useHarness` for `node:test`.
- **CLI (`bin/avr32-harness.js`).**
- **Firmware repos.** They include this repo as a submodule at `harness/`, and keep
  their own e2e tests (`tests/e2e/`) and perf scenarios (`tests/perf/`).

## Performance (secondary)

1. Done: deterministic callgrind instruction counts of firmware code per scenario,
   compared against a baseline ref. A relative signal, not AVR32 timing.
2. Later: AVR32 build metrics (flash/RAM use, per-function size, stack frames) using
   the `dewb/monome-build` toolchain container in the VM.

## Fidelity gaps

See `README.md`. The main gaps of the native backend (the AVR32 backend has none
of these):

- Interrupt work never preempts main loop code, and code takes no virtual time.
- Native layout and endianness differ from AVR32.
- USB disk mode and MIDI aren't emulated.

## Status and next steps

- Done:
  - core and module split
  - teletype and ansible
  - grid and arc
  - racks over i2c
  - profiles
  - teletype and ansible wired up on their `test-harness` branches, with their e2e
    tests in `tests/e2e/`
  - the AVR32 backend (`avr32emu/`): decoder verified against the firmware
    listings, ISA self-tests, differential runs against the native backend
    (`avr32emu/DISCREPANCIES.md`), a teletype bug hunt (`avr32emu/BUGS.md`)
- Later:
  - MIDI
  - USB disk mode (preset files)
  - perf layer 2
  - AVR32 backend: ansible e2e run, tick-rate calibration against hardware
    (`avr32emu/TODO.md`)
