# monome-avr32-test-harness

> **Credit:** this test harness builds on [monome-rack](https://github.com/Dewb/monome-rack) by [Dewb](https://github.com/Dewb)

End-to-end testing of firmware for libavr32 based monome eurorack modules (teletype
and ansible) without flashing hardware. The firmware runs unmodified in an emulator
inside a lima VM, either compiled natively against mock hardware (`emu/`, fast) or
as its real AVR32 build in an instruction-level emulator (`avr32emu/`, faithful);
see Backends below. Tests and agents can:

- type on teletype's keyboard and read its screen
- press grid keys, turn arc encoders, and read their LEDs
- press panel buttons and send triggers
- measure CV and TR outputs and i2c traffic

Time is virtual and deterministic. Modules can be linked in a rack that shares an
i2c bus and a clock, so you can test teletype driving ansible.

See `PLAN.md` for the design and its rationale.

## Use from a firmware repo

Add this repo as a submodule (by convention at `harness/`), and keep the firmware's
own e2e tests in `tests/e2e/*.test.ts`:

```sh
git submodule add <url> harness
harness/bin/avr32-harness.js test   # runs tests/e2e/*.test.ts of the worktree
```

The module (teletype or ansible) is detected from the worktree.

Requirements:

- macOS or Linux host with [lima](https://lima-vm.io) (`limactl`) 2.x
- node 24 or later
- the firmware's `libavr32` submodule checked out
- `npm install` in this repo only for type checking or building `dist/`; there are no
  runtime dependencies

The first command creates the `avr32-harness` VM from `lima/avr32-harness.yaml`. It
mounts the repo roots it's used with (main checkouts, which contain worktrees) at the
same paths. Using a repo that isn't mounted yet adds a mount and restarts the VM.
The first build of a worktree takes ~30s; after that builds are incremental.

## CLI

`harness/bin/avr32-harness.js` (here: `bin/avr32-harness.js`). It acts on the
worktree containing the cwd, or on `-w PATH`. `--help` lists every command.

```sh
H=harness/bin/avr32-harness.js
$H start                      # build, boot; prints a session id
$H state                      # time, CV volts, TR, module state
$H advance 500                # virtual ms
$H log --type cv,tr           # timestamped output changes
$H trigger 1                  # pulse trigger input 1
$H grid connect; $H grid press 0 0; $H grid show
$H arc connect; $H arc turn 0 20; $H arc show
$H button front tap
$H stop --all

# teletype
$H run "CV 1 V 5" "TR.P 2"    # type live mode commands
$H key win-f1                 # chords; see Keys below
$H screen [--png s.png]

# ansible
$H preset-dump > preset.json
$H start --preset preset.json
$H patch in1 on               # cable in IN1: external clock

# a rack: ansible linked to a teletype (from another worktree)
$H start -w ~/repos/teletype-ev   # -> s1
$H start --link s1                # ansible in the cwd's worktree, linked to s1
$H run -s s1 "CV 5 V 3"           # teletype drives ansible's CV 1
```

Sessions persist between commands. Commands act on the latest session for the
worktree unless given `-s ID`. Add `--json` for machine readable output.

## Backends

Two emulators run the firmware; both speak the same protocol and the whole
CLI/library works on either:

- `native` (default): the firmware's sources compiled for Linux against mock
  hardware (`emu/`). Fast (boots in zero virtual time, runs far faster than real
  time), with the fidelity gaps listed under "How it works".
- `avr32`: the firmware's own AVR32 build (`module/teletype.elf`,
  `src/ansible.elf`) run instruction by instruction with the UC3B peripherals
  modelled (`avr32emu/`). What the hardware does, including CPU exceptions,
  interrupt timing, the real tick rate and poll phases, at about half real time.
  Use it to confirm a native result, to chase timing or memory bugs, or as a final
  pass; `avr32emu/BUGS.md` lists firmware bugs only this backend shows.

Select with `--backend avr32` on `build`, `start` and `test`, or with
`AVR32_HARNESS_BACKEND=avr32` (the library's `Harness.connect({ backend })` and
per-session `{ backend }` override it). The avr32 backend needs the firmware's ELF
in the worktree: `$H firmware` builds it with the `dewb/monome-build` toolchain
container in the `monome-build-fw` lima VM (`AVR32_BUILD_VM`), the same way the
firmware is built for flashing. Rebuild it after changing firmware sources; the
native backend rebuilds itself from the sources on `start`.

```sh
$H firmware                   # module/teletype.elf (or src/ansible.elf)
$H start --backend avr32
$H run "CV 1 V 5"; $H state
AVR32_HARNESS_BACKEND=avr32 $H test
```

Timing differs between the backends by design, and tests written against native
timing can fail on avr32 where they sample at exact poll edges:

- Boot takes the firmware's real init time (about 1.5 s virtual); `TIME` and
  absolute timestamps in the log are offset by it.
- The tick is the firmware's own 1001.6 Hz (TC RC=468), not an ideal 1 kHz.
- Inputs land at the next poll (47 ms HID, 20 ms grid/arc, 50 ms keys) instead of
  immediately. Advance a little past a poll before asserting.
- Profiling (`--profile`, `perf`) is native only.

Time only moves on commands that advance it (`advance`, held keys, `wait-text`,
grid presses). For example:

- teletype refreshes its screen every 63ms
- ansible scans its buttons every 50ms
- grids are polled every 20ms

So advance a little after an input before looking for its effect.

## Library

```ts
import { test } from "node:test";
import assert from "node:assert/strict";
import { useHarness } from "../../harness/src/index.ts"; // or the built dist/

const { teletype, ansible } = useHarness(); // per test file; cleans up sessions

test("kria fires a trigger", async () => {
  const ans = await ansible();
  await ans.grid.connect();
  await ans.grid.press(0, 0);
  const mark = (await ans.state()).logSeq;
  await ans.advance(1000);
  const edges = await ans.log(mark, ["tr"]);
  assert.ok(edges.some((e) => e.type === "tr" && e.ch === 1 && e.high));
});
```

Every session (`Session`) has:

- time: `advance`, `waitFor`
- outputs: `state`, `cv`, `tr`, `log`
- inputs: `trIn`, `trigger`, `button`, `pressButton`
- i2c: `iiWrite` and `iiRead` (act as a leader), `iiResponse` (canned replies from
  absent followers)
- devices: `grid` (`connect`, `press`, `key`, `chord`, `leds`) and `arc` (`connect`,
  `turn`, `leds`)
- persistence: `nvramSave`, and the `nvram` option to boot from a saved image
- raw emulator commands: `exec`

Module sessions add:

- `TeletypeSession`:
  - keyboard: `type`, `key`, `command`
  - screen: `screen`, `screenText`, `waitForText`
  - inputs: `setIn`, `setParam`, `front`, `pressFront`
  - state: `vars`, `sceneDump`
  - the `scene`, `scenes` and `sceneSelect` options
- `AnsibleSession`:
  - buttons: `pressKey`, `pressFront`, `longPressFront`
  - `patchIn1`, `presetDump`, `mode`
  - the `preset` option

`Harness` offers `session` (module detected), `teletype`, `ansible`, `attach` and
`build`. Pass `link: otherSession` to put a session in the other's rack. Everything
is typed; see `src/`.

## Racks

Linked sessions share an i2c bus and a clock:

- Whichever member advances time drives the others in lockstep.
- An i2c write or read addressed to another member's follower address is delivered
  to it synchronously, through the firmware's own follower handlers.
- Transfers to addresses no member listens on behave as in a solo session: they're
  logged, and reads return `iiResponse` replies.

Linking happens after both have booted, with the clocks aligned to the later one.

## Keys (teletype)

Chords name physical keys joined with `-`: modifiers `ctrl shift alt win` (and
`rctrl rshift ralt rwin`, aliases `cmd`, `opt`), then a key. Keys are:

- letters and digits
- `f1`-`f12`
- `enter esc tab space backspace delete up down left right home end pageup pagedown
  printscreen capslock`
- `kp0`-`kp9`
- punctuation

`capslock-x` holds CapsLock around x.

## Performance

```sh
$H perf tests/perf/scenario.ts                     # profile a scenario
$H perf tests/perf/scenario.ts --baseline main     # compare with a git ref
```

A scenario module exports `{ session?: options, run(session) }`. It runs under
callgrind and reports deterministic instruction counts of firmware code, excluding
mock hardware:

- `boot`: until `main()` first waits for an event
- `interrupts`: timer interrupt work
- `events`: main loop work
- the top functions

With `--baseline`, the ref is checked out (cached under
`.git/avr32-harness/baselines/`) and built with this harness. Per-function changes
are listed.

Counts are x86-64 instructions, so treat them as a relative signal. Real timing
needs hardware.

## How it works, and fidelity gaps

This section describes the native backend; `avr32emu/README.md` describes the
AVR32 one, which has none of the gaps below except USB disk mode and MIDI.

The native emulator is the firmware's sources built natively for Linux against mock
hardware (`emu/`). The firmware's own `main()` runs on a separate stack and yields
when its event queue is empty. `delay_ms` advances virtual time and runs timer
interrupts, as on hardware.

Gaps:

- **Timing:** timer interrupt work never preempts main loop code, and code takes no
  virtual time. Races between interrupt and main loop code, and CPU overload, are
  invisible.
- **Architecture:** the native build is 64-bit little-endian; AVR32 is 32-bit
  big-endian. NVRAM images aren't interchangeable with hardware, and ansible preset
  fields stored as raw bytes (e.g. tuning) differ in byte order. `rand()` comes from
  glibc, so random sequences differ from hardware (but are repeatable).
- **Native traps:** x86 traps on integer division by zero, which AVR32 doesn't. The
  emulator then exits with a backtrace on stderr, which points at a firmware bug the
  hardware hides.
- **Not emulated:** USB disk mode, MIDI, analog noise, and teletype screen-text
  decoding when the screen is flipped.

## Troubleshooting

- `$H vm logs` shows the daemon log.
- `$H vm restart-daemon` restarts the daemon. Do this after changing `src/daemon.ts`
  or `src/emu-process.ts`. Bump `PROTOCOL_VERSION` when changing the RPC protocol,
  so clients restart old daemons automatically.
- `limactl shell avr32-harness` opens a shell in the VM. Builds live in
  `~/.cache/avr32-harness/build/`.
- "module/teletype.elf not found" on the avr32 backend: run `$H firmware` (needs
  the `monome-build-fw` VM with the `dewb/monome-build` image).

## Development

`npm install && npm run typecheck`. The tests live in the firmware repos (teletype
and ansible `tests/e2e/`); run them there against a harness checkout with your
changes. Adding a module means adding
`emu/modules/<name>/{module.mk,module.c}` (see `emu/README.md`), a board in
`avr32emu/src/board_<name>.c` (see `avr32emu/README.md`), a `Session`
subclass, and detection in `src/harness.ts`. The avr32 emulator builds and runs
on the host too (`make -C avr32emu`), which is the quickest way to work on it.

## License

GPL-2.0 (see `LICENSE`), the license of monome-rack, whose mock hardware this
harness adapts (`emu/mock/include/` and parts of `emu/core/hw.c` and
`emu/modules/`). `avr32emu/` is original; its decoder table is generated from
binutils' AVR32 opcode tables (`avr32emu/docs/binutils/`, GPL). The firmware it builds (teletype, ansible, libavr32) is GPL-2.0
too.
