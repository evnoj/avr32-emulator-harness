# Plan

Goal: let coding agents test firmware changes end-to-end without flashing hardware.
The target modules are the libavr32 based monome modules teletype and ansible, with
room for more.

## Principles

- **Artifacts in.** The harness runs built files from an artifact directory. It
  never builds firmware, and knows nothing about a repo's layout or version
  control. The repo that integrates the harness builds what the harness needs and
  manages those files; the harness documents what they are and provides the tool
  for the one build only it can do (the native backend's).
- **One container per checkout and harness version.** The daemon and both
  emulators live in an image. A client finds or starts the container for its image
  and artifact directory, so checkouts and harness versions never share state.
- **Standard container practice.** Any docker-compatible tool (`CONTAINER_TOOL`),
  a published loopback port, read-only mounts, no host paths baked in.

## Approach

Two backends run the firmware; an instance's backend follows from its artifact.

- **native:** each module's firmware (its sources and the logic parts of
  `libavr32/`) is compiled for Linux against a mock of the AVR32 hardware layer.
  The mock is derived from [monome-rack](https://github.com/Dewb/monome-rack)
  (GPL-2). Firmware sources are not modified. Fast, for iteration.
- **avr32:** the firmware's real AVR32 build runs in `avr32emu/`, an
  instruction-level emulator of the AT32UC3B0512 written for this harness. About
  half real time, but faithful: real init time, tick rate, poll phases, interrupt
  preemption and CPU exceptions. For confirmation, and for the bugs only it shows
  (`avr32emu/BUGS.md`).

Alternatives that were rejected:

- **QEMU for AVR32:** the only maintained fork has no UC3B peripheral models and
  isn't cycle accurate, which is why `avr32emu/` was written instead.
- **VCV Rack as the host:** it adds a GUI and real-time scheduling, which make tests
  slow and non-deterministic. The firmware doesn't depend on it.
- **A shared VM with one daemon** (the first design, with lima): two repos pinning
  different harness versions evicted each other's daemon, and the daemon built
  firmware from git worktrees it had to be told about.

## Components

- **Image (`Containerfile`, `container/`).** The daemon, a prebuilt `avr32emu`, and
  the toolchain for `build-native`. Its id is the identity of a harness version.
- **Make rules (`harness.mk`).** For firmware repos: build the image, build the
  native binary. Incremental.
- **Native emulator (`emu/`).** A shared core plus one directory per module.
  - The firmware's own `main()` runs on a coroutine stack. Time is virtual.
  - Grid and arc are virtual mext devices under libavr32's `monome.c`.
- **AVR32 emulator (`avr32emu/`).** Same command protocol as `emu/`.
- **Daemon (`src/daemon.ts`).** Runs in the container. It starts an emulator per
  instance, groups instances into racks, brokers their i2c bus, keeps their clocks
  in step, and serves JSON-RPC on a TCP port.
- **Runtime (`src/runtime.ts`).** Host side: finds or starts the container.
- **TypeScript client library (`src/`).** `Harness`, `Instance`, `Rack`,
  `TeletypeInstance`, `AnsibleInstance` and `useHarness` for `node:test`.
- **CLI (`bin/avr32-harness.js`).**
- **Firmware repos.** They include this repo as a submodule at `harness/`, build
  the artifacts with make (wrapped in mise tasks), and keep their own e2e tests
  (`tests/e2e/`) and perf scenarios (`tests/perf/`).

## Performance (secondary)

1. Done: deterministic callgrind instruction counts of firmware code per scenario,
   compared against a baseline binary. A relative signal, not AVR32 timing.
2. Later: AVR32 build metrics (flash/RAM use, per-function size, stack frames), and
   cycle counts from the avr32 backend.

## Fidelity gaps

See `README.md`. The main gaps of the native backend (the AVR32 backend has none
of these):

- Interrupt work never preempts main loop code, and code takes no virtual time.
- Native layout and endianness differ from AVR32.

USB disk mode and MIDI aren't emulated on either backend.

## Status and next steps

- Done:
  - core and module split; teletype and ansible; grid and arc; racks over i2c
  - profiles
  - the AVR32 backend: decoder verified against the firmware listings, ISA
    self-tests, differential runs against the native backend
    (`avr32emu/DISCREPANCIES.md`), a teletype bug hunt (`avr32emu/BUGS.md`)
  - artifacts-in, containers, instances and racks (this design)
- Next:
  - a realism mode for the i2c bus, as a property of a rack whose members are all
    on the avr32 backend: every module sees the address phase and its own TWI
    peripheral decides (general call, address conflicts); bytes take time; clock
    stretching from the follower's interrupt latency; then multi-master
    arbitration, which needs the emulators stepped in fine lockstep
  - running the avr32 emulator as a host process (it needs no Linux)
- Later:
  - MIDI
  - USB disk mode (preset files)
  - tick-rate calibration against hardware (`avr32emu/TODO.md`)
