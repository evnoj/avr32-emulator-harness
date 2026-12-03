# monome-avr32-test-harness

> **Credit:** this test harness builds on [monome-rack](https://github.com/Dewb/monome-rack) by [Dewb](https://github.com/Dewb)

End-to-end testing of firmware for libavr32 based monome eurorack modules (teletype
and ansible) without flashing hardware. The firmware runs unmodified in an emulator,
in a container. Tests and agents can:

- type on teletype's keyboard and read its screen
- press grid keys, turn arc encoders, and read their LEDs
- press panel buttons and send triggers
- measure CV and TR outputs and i2c traffic

Time is virtual and deterministic. Modules can share a rack, with an i2c bus and a
clock, so you can test teletype driving ansible.

See `PLAN.md` for the design and its rationale.

## What the harness needs

The harness runs built firmware. It never builds it, and it knows nothing about
your repo's layout or version control. You hand it an **artifact directory**
(default `build/harness/`) containing:

- **`.image`**: the id of the harness image, written by `make harness-image`.
- **`MODULE.native`** (e.g. `teletype.native`): the firmware compiled for Linux
  against mock hardware, for the *native* backend. Only this harness can make it,
  with `make harness-native` (the image's `build-native` tool), from a firmware
  source tree with its `libavr32/` checked out.
- **`MODULE.elf`** (e.g. `teletype.elf`): the firmware's own AVR32 build, for the
  *avr32* backend. This is the ELF your normal firmware build produces
  (`module/teletype.elf`, `src/ansible.elf`), with its symbols and DWARF debug
  info. Building it is your repo's job; copy or link it into the directory.

You need only the artifacts for the backend you use. Requirements on the host: a
container tool (`docker`, `podman` or `nerdctl`; set `CONTAINER_TOOL`, default
`docker`), node 24 or later, and make.

### Use from a firmware repo

Add this repo as a submodule (by convention at `harness/`) and include its make
rules from your makefile:

```make
CONTAINER_TOOL ?= docker
HARNESS_MODULE := teletype          # or ansible
-include harness/harness.mk

# your own rule for the AVR32 ELF, ending with a copy into $(HARNESS_ARTIFACTS)
```

- `make harness-image` builds the image from the submodule and records its id.
- `make harness-native` compiles `HARNESS_SRC` (default `.`) into
  `$(HARNESS_ARTIFACTS)/$(HARNESS_MODULE).native`. It is incremental: objects stay
  in `$(HARNESS_ARTIFACTS)/native/`. Sources are mounted read-only.

Keep your e2e tests in `tests/e2e/*.test.ts` and run them with node's test runner
once the artifacts exist:

```sh
make harness-native && node --test tests/e2e/*.test.ts
```

The teletype and ansible repos wrap this in [mise](https://mise.jdx.dev) tasks
(`mise run test`, `mise run test:avr32`), which is the pattern to copy.

## Backends

Two emulators run the firmware. Which one an instance uses follows from the
artifact it is started from, and the whole CLI and library work on either:

- **native** (`MODULE.native`, the default): the firmware's sources compiled for
  Linux against mock hardware (`emu/`). Fast: boots in zero virtual time and runs
  far faster than real time. Has the fidelity gaps listed under "How it works".
- **avr32** (`MODULE.elf`): the real AVR32 binary, run instruction by instruction
  with the UC3B peripherals modelled (`avr32emu/`). What the hardware does,
  including CPU exceptions, interrupt timing, the real tick rate and poll phases, at
  about half real time. Use it to confirm a native result, to chase timing or
  memory bugs, or as a final pass; `avr32emu/BUGS.md` lists firmware bugs only this
  backend shows.

The library and CLI pick `MODULE.native` unless told otherwise: pass
`--backend avr32` / `{ backend: "avr32" }`, set `AVR32_HARNESS_BACKEND=avr32`, or
name an artifact explicitly.

Timing differs between the backends by design, and tests written against native
timing can fail on avr32 where they sample at exact poll edges:

- Boot takes the firmware's real init time (about 1.5 s virtual); `TIME` and
  absolute timestamps in the log are offset by it.
- The tick is the firmware's own 1001.6 Hz (TC RC=468), not an ideal 1 kHz, so
  compare intervals with a small tolerance.
- Inputs land at the next poll (47 ms HID, 20 ms grid/arc, 50 ms keys) instead of
  immediately. Advance a little past a poll before asserting.
- Profiling (`--profile`, `perf`) is native only.

## Instances and racks

An **instance** is one running module: one emulator process started from one
artifact. Grids, arcs and keyboards attach to an instance.

Every instance is in a **rack**, which shares an i2c bus and a clock. An instance
started alone is a rack of one.

- Time belongs to the rack: advancing it (or any command that takes time, like a
  key press on one module) advances every member in lockstep.
- An i2c write or read addressed to another member's follower address is delivered
  to it synchronously, through the firmware's own follower handlers.
- Transfers to addresses no member listens on are logged, and reads return
  `iiResponse` replies.

Join a rack by name when starting an instance (`--rack NAME`, `{ rack }`); the
newcomer boots and its clock is aligned with the rack's. Or start several modules
together (`harness.rack([...])`), like powering on a case: all boot before the bus
connects them.

## CLI

`harness/bin/avr32-harness.js` (here: `bin/avr32-harness.js`). It acts on the
artifact directory `build/harness` in the cwd, or `--artifacts DIR` /
`$AVR32_HARNESS_ARTIFACTS`. `--help` lists every command.

```sh
H=harness/bin/avr32-harness.js
$H start teletype             # prints the instance's id
$H state                      # time, CV volts, TR, module state
$H advance 500                # virtual ms
$H log --type cv,tr           # timestamped output changes
$H trigger 1                  # pulse trigger input 1
$H button front tap
$H stop

# teletype
$H run "CV 1 V 5" "TR.P 2"    # type live mode commands
$H key win-f1                 # chords; see Keys below
$H screen [--png s.png]

# ansible
$H start ansible; $H grid connect; $H grid press 0 0; $H grid show
$H arc connect; $H arc turn 0 20; $H arc show
$H preset-dump > preset.json
$H start ansible --preset preset.json
$H patch in1 on               # cable in IN1: external clock

# the real AVR32 binary instead of the native build
$H start teletype --backend avr32      # or: $H start teletype.elf

# a rack: teletype and ansible on one i2c bus (needs both modules' artifacts)
$H start teletype --name tt --rack case
$H start ansible --name ans --rack case
$H run -i tt "CV 5 V 3"       # teletype drives ansible's CV 1
$H advance -r case 100
$H state -i ans
$H stop -r case
```

Instances persist between commands. A command acts on `-i ID|NAME`; without it,
on the only running instance, and it fails if there are several. Add `--json` for
machine readable output.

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

const { teletype, ansible, rack } = useHarness(); // per test file; cleans up after

test("kria fires a trigger", async () => {
  const ans = await ansible();
  await ans.grid.connect();
  await ans.grid.press(0, 0);
  const mark = (await ans.state()).logSeq;
  await ans.advance(1000);
  const edges = await ans.log(mark, ["tr"]);
  assert.ok(edges.some((e) => e.type === "tr" && e.ch === 1 && e.high));
});

test("teletype drives ansible over i2c", async () => {
  const r = await rack([{ module: "teletype" }, { module: "ansible" }]);
  const [tt, ans] = r.instances;
  // ...
});
```

`useHarness()` and `Harness.connect()` take `{ artifacts, backend }`, defaulting to
`$AVR32_HARNESS_ARTIFACTS` (else `build/harness`) and `$AVR32_HARNESS_BACKEND` (else
native).

Every instance (`Instance`) has:

- time: `advance`, `waitFor`
- outputs: `state`, `cv`, `tr`, `log`
- inputs: `trIn`, `trigger`, `button`, `pressButton`
- i2c: `iiWrite` and `iiRead` (act as a leader), `iiResponse` (canned replies from
  absent followers)
- devices: `grid` (`connect`, `press`, `key`, `chord`, `leds`) and `arc` (`connect`,
  `turn`, `leds`)
- persistence: `nvram`, `nvramSave`, and the `nvram` option to boot from a saved image
- raw emulator commands: `exec`

Module instances add:

- `TeletypeInstance`:
  - keyboard: `type`, `key`, `command`
  - screen: `screen`, `screenText`, `waitForText`
  - inputs: `setIn`, `setParam`, `front`, `pressFront`
  - state: `vars`, `sceneDump`
  - the `scene`, `scenes` and `sceneSelect` options
- `AnsibleInstance`:
  - buttons: `pressKey`, `pressFront`, `longPressFront`
  - `patchIn1`, `presetDump`, `mode`
  - the `preset` option

`Harness` offers `teletype`, `ansible`, `instance` (any artifact), `rack`, `attach`
and `attachRack`. Everything is typed; see `src/`.

### Scripting

For anything with loops, waits or conditions, write a script against the library
instead of chaining CLI calls. Node runs TypeScript directly:

```ts
// node script.ts, from the firmware repo
import { Harness } from "./harness/src/index.ts";

const h = await Harness.connect();
const tt = await h.teletype();
await tt.command("M 100");
await tt.advance(2000);
console.log(JSON.stringify(await tt.log(0, ["tr"])));
await tt.close();
h.close();
```

Scripts and the CLI share instances: `h.attach("tt")` picks up one started with
`start --name tt`, and an instance a script leaves running can be inspected with
the CLI.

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
$H perf tests/perf/scenario.ts --artifact teletype.native
$H perf tests/perf/scenario.ts --artifact teletype.native --baseline old.native
```

A scenario module exports `{ instance?: options, run(instance) }`. It runs a native
binary under callgrind and reports deterministic instruction counts of firmware
code, excluding mock hardware:

- `boot`: until `main()` first waits for an event
- `interrupts`: timer interrupt work
- `events`: main loop work
- the top functions

With `--baseline`, a second native binary is profiled and per-function changes are
listed. Producing it is up to you, e.g. `make harness-native` with `HARNESS_SRC`
pointing at another checkout and the result renamed.

Counts are x86-64 instructions, so treat them as a relative signal. Real timing
needs hardware, or the avr32 backend.

## How it runs

There is one container per pair of harness image and artifact directory, so every
checkout, and every harness version, gets its own. The client (a test, the CLI, a
script) computes the container's name from the image id in `.image` and the
directory's absolute path, and asks `$CONTAINER_TOOL` about it:

- If it is running, the client reads its published port and token and connects.
- If not, the client starts it, with the artifact directory mounted read-only and
  the daemon's port published on loopback at a port the runtime picks.

Inside, a daemon (`src/daemon.ts`) starts one emulator process per instance, brokers
the i2c bus between rack members and keeps their clocks in step. It exits, and the
container with it, after ten minutes with no instances and no clients;
`$H down` stops it at once. Rebuilding the image gives a new id, hence a new
container, and the old one is replaced.

Scenes, presets and NVRAM images travel over the connection by value, so nothing
else is shared with the container.

### The native backend, and its fidelity gaps

`avr32emu/README.md` describes the AVR32 backend, which has none of the gaps below
except USB disk mode and MIDI.

The native emulator is the firmware's sources built for Linux against mock hardware
(`emu/`). The firmware's own `main()` runs on a separate stack and yields when its
event queue is empty. `delay_ms` advances virtual time and runs timer interrupts, as
on hardware.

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

- `$H status` shows the container for the artifact directory; `$H logs` its daemon
  log; `$H down` stops it.
- "`.image` not found": run `make harness-image` (or your repo's build task).
- The container tool says the image is unknown: it was removed after `.image` was
  written. `make -B harness-image` builds it again.
- "MODULE.native not found": build the artifact; the harness never does.
- "speaks emulator protocol N": the native binary was built by another harness
  version; rebuild it with `make harness-native`.
- A different container tool: `CONTAINER_TOOL=podman`. The same variable is read by
  `harness.mk` and by the client.

## Development

`npm install && npm run typecheck`. The tests live in the firmware repos (teletype
and ansible `tests/e2e/`); run them there against a harness checkout with your
changes. Editing anything under `src/`, `emu/` or `avr32emu/src/` changes the
image, so `make harness-image` rebuilds it and clients move to a new container.

Adding a module means adding `emu/modules/<name>/{module.mk,module.c}` (see
`emu/README.md`), a board in `avr32emu/src/board_<name>.c` (see
`avr32emu/README.md`), and an `Instance` subclass. The avr32 emulator also builds
and runs directly on the host (`make -C avr32emu`), which is the quickest way to
work on it.

## License

GPL-2.0 (see `LICENSE`), the license of monome-rack, whose mock hardware this
harness adapts (`emu/mock/include/` and parts of `emu/core/hw.c` and
`emu/modules/`). `avr32emu/` is original; its decoder table is generated from
binutils' AVR32 opcode tables (`avr32emu/docs/binutils/`, GPL). The firmware it
runs (teletype, ansible, libavr32) is GPL-2.0
too.
