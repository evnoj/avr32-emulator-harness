# teletype test harness

End-to-end testing of teletype firmware changes without flashing hardware. The
firmware runs in an emulator inside a lima VM. Tests and agents type on its
keyboard, turn its knobs, send triggers, and observe its screen, CV and TR outputs
and i2c traffic, all on deterministic virtual time.

See `PLAN.md` for the design and its rationale.

## Requirements

- macOS or Linux host with [lima](https://lima-vm.io) (`limactl`) 2.x
- node 24+
- `cd harness && npm install` (dev dependencies only: TypeScript, for type checking
  and building `dist/`)
- the `libavr32` submodule checked out in the worktree under test

The first command creates the `tt-harness` VM from `lima/tt-harness.yaml`. It mounts
the repo root (containing all worktrees) at the same path. The VM takes a few minutes
to create the first time. The first build of a worktree takes ~30s; after that builds
are incremental.

## CLI

`harness/bin/tt-harness.js`. Run from inside the
worktree to test, or pass `-w PATH`.

```sh
tt-harness start --scene presets/tt00.txt   # build, boot; prints a session id
tt-harness run "CV 1 V 5" "TR.P 2"           # type live mode commands
tt-harness key win-f1                        # chords; see "Keys" below
tt-harness type 'X 1\n'
tt-harness advance 500                       # virtual ms
tt-harness screen                            # decoded screen text
tt-harness screen --png /tmp/s.png           # image (4x scale)
tt-harness state                             # time, mode, CV volts, TR
tt-harness log --type cv,tr                  # timestamped output changes
tt-harness trigger 1; tt-harness in 2.5; tt-harness param 0.5
tt-harness button tap
tt-harness vars; tt-harness scene-dump
tt-harness stop --all
```

Sessions persist between commands. Commands act on the most recently started session
unless given `-s ID`. Add `--json` for machine-readable output. `tt-harness --help`
lists everything.

Sessions don't advance time on their own. Time only moves on `advance`, while keys
are held, and in `wait-text`. Remember to advance at least 63ms (one screen
refresh) before reading the screen.

## Library

```ts
import { test } from "node:test";
import assert from "node:assert/strict";
import { Harness } from "../harness/src/index.ts"; // or the built dist/index.js

const h = await Harness.connect(); // VM + daemon started as needed
const tt = await h.session({ scene: sceneText }); // fresh, booted teletype
await tt.command("CV 1 V 5"); // type + enter + one screen refresh
assert.ok(Math.abs((await tt.cv(1)) - 5) < 0.01);
await tt.key("shift-f1");
await tt.trigger(3);
const lines = await tt.screenText();
const edges = await tt.log(mark, ["tr"]);
await tt.close();
h.close();
```

`Session` covers keys (`type`, `key`, `command`, `sendReports`), time (`advance`,
`waitFor`, `waitForText`), inputs (`trIn`, `trigger`, `setIn`, `setParam`, `button`,
`pressButton`, `iiResponse`), observation (`state`, `cv`, `tr`, `mode`, `screen`,
`screenText`, `log`, `vars`, `sceneDump`), and raw emulator commands (`exec`; see
`emu/README.md`). Everything is typed; see `src/session.ts`.

## Tests

`tests/*.test.ts` use `node:test`. Run them with `tt-harness test` (or
`npm test` in `harness/`). `tests/helpers.ts` has `useHarness()`, which connects
once per file and cleans up sessions, and `scene()`, which builds scene text from
scripts. A full run takes a few seconds. Add tests next to the existing ones when
changing firmware behavior.

## Keys

Chords name physical keys joined with `-`: modifiers `ctrl shift alt win` (and
`rctrl rshift ralt rwin`, aliases `cmd`, `opt`), then a key. Keys are letters, digits,
`f1`-`f12`, `enter esc tab space backspace delete up down left right home end
pageup pagedown printscreen capslock`, `kp0`-`kp9` and punctuation.
`capslock-x` holds CapsLock (ctrl in this firmware) around x.

This firmware swaps alt and win in its bindings. A binding documented as `alt-F1`
(edit script 1) is `win-f1` here, and `win-esc` is `alt-esc`.

## Performance

```sh
tt-harness perf perf/busy-scene.ts                  # profile a scenario
tt-harness perf perf/busy-scene.ts --baseline main  # compare with a git ref
```

A scenario module (`perf/*.ts`) exports `{ session?: SessionOptions, run(session) }`.
It runs under callgrind and reports deterministic instruction counts of firmware
code, excluding mock hardware:

- `boot`: `initialize_module`
- `interrupts`: timer interrupt work
- `events`: main loop handlers
- the top functions

With `--baseline`, the ref is checked out (cached under
`.git/tt-harness/baselines/`) and built with this worktree's emulator. Per-function
self-instruction changes are listed.

Counts are x86-64 instructions, so treat them as a relative signal. Real timing
needs hardware (`module/profile.h`, `TELETYPE_PROFILE`).

## Fidelity gaps

- Timer interrupt work never preempts main loop code, and code takes no virtual
  time. Races between interrupt and main loop code, and CPU overload, are invisible.
- 64-bit little-endian native build versus 32-bit big-endian AVR32 with
  `-fshort-enums`. NVRAM images aren't interchangeable with hardware.
- `rand()` comes from glibc, not newlib, so random sequences differ from hardware
  (but are repeatable).
- Not emulated: USB disk mode, grid, MIDI, the boot delay, analog noise.
- Screen text decoding assumes the screen isn't flipped (`device_config.flip`);
  pixels are still correct when it is.

## Troubleshooting

- `tt-harness vm logs` shows the daemon log.
- `tt-harness vm restart-daemon` restarts it. Do this after changing
  `src/daemon.ts` or `src/emu-process.ts`. Bump `PROTOCOL_VERSION` when changing the
  RPC protocol, so clients restart old daemons automatically.
- Build failures are reported with compiler output.
- `limactl shell tt-harness` opens a shell in the VM. Builds live in
  `~/.cache/tt-harness/build/`.
