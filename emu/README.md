# emulator

A native, headless build of a libavr32 based module's firmware, compiled unmodified
against mock AVR32 hardware. The mock layer (`core/hw.c`, `mock/include/`) is derived
from [monome-rack](https://github.com/Dewb/monome-rack)'s `firmware/mock_hardware`
(GPL-2). Most users should drive it through the harness (`../README.md`).

## Building

Linux only (GNU ld `--wrap`, `objcopy`). It is built in the harness image, by
`make harness-native` in a firmware repo (see `../harness.mk`), which runs:

```
build-native MODULE        # in the container: sources at /src, output at /out
```

and that is this makefile:

```
make -C emu MODULE=ansible REPO=/path/to/firmware BUILD_DIR=/path/to/build GIT_VERSION=...
```

The makefile never calls git and never writes into `REPO`.

Layout:

- `core/`: shared by all modules.
  - `main.c`: runner, time, command loop
  - `hw.c`: GPIO, SPI DACs, screen, flash, i2c
  - `bus.c`: i2c between emulators
  - `monome_dev.c`: grid/arc
- `modules/<name>/module.mk`: firmware sources and flags, and symbol renames.
- `modules/<name>/module.c`: board pins, module commands and state.

Build tricks that keep firmware sources untouched:

- `objcopy` renames the firmware's `main` to `firmware_main`. Modules can rename
  and globalize more symbols (teletype exposes its static `mode`; ansible renames
  its `clock` global, which would shadow libc's).
- `event_post` and `event_next` are wrapped with `--wrap`.
- Ansible's `const` flash struct `f` lives in a section made writable with
  `objcopy`. Its defining file is compiled with `-Dconst=` so gcc doesn't fold reads
  of the zero-initialized struct to constants.
- `-no-pie`: firmware stores function pointers in flash, so NVRAM images saved by
  one run must stay valid in the next.

## Execution model

- The firmware's `main()` runs on its own stack. When its main loop asks for an event
  and the queue is empty, it yields to the emulator.
- Time is virtual. Each 1ms tick runs the timer interrupt (`process_timers`), then
  resumes the main loop until it waits again.
- `delay_ms`/`delay_us` advance time and run timer interrupts but not the main loop,
  as busy waits do on hardware.
- Input interrupts (trigger inputs, the teletype front button) post their event and
  resume the main loop at once.
- Keyboard (teletype) and grid/arc input go through the firmware's own USB polling.
  A HID report must be held for at least the 47ms HID poll, and grid keys are read at
  the 20ms serial poll.
- `rand()` is seeded with 1. SIGFPE prints a backtrace to stderr and exits with 3.

## Protocol

One command per line on stdin; one JSON object per line on stdout. Every response
has `"ok"`; failures add `"error"`. Binary and text payloads are hex.

Core commands, for any module:

- `hello` returns `backend`, `module` and `protocol` (`EMU_PROTOCOL` in
  `core/emu.h`). The daemon sends it first and refuses a binary built for
  another protocol version.
- `boot` runs `main()` until it first waits for an event.
- `advance MS`: run MS ticks. In a rack, other members follow.
- `follow MS`: advance without driving the rack (used by the daemon).
- `state` returns:
  - `module`, `t` (ms), `booted`
  - `cv` (12-bit DAC values, CV 1-4), `tr`, `adc`
  - `ii_addr` (follower address or -1), `monome` (`none`/`grid`/`arc`)
  - `event_drops`, `log_seq`
  - plus module fields
- `log SINCE [LIMIT]` returns output changes from sequence number SINCE:
  - `cv` (`ch` 0-3, `value`) and `tr` (`ch`, `value`)
  - `ii_tx` and `ii_rx` (`addr`, `data`)
  - Up to 65536 entries are kept. `next` and `oldest` are sequence numbers.
- `adc CH VALUE`: raw 12-bit ADC value.
- i2c:
  - `ii_response ADDR CMD HEX`: what a read from ADDR returns after a write
    starting with CMD, for followers outside the rack.
  - `ii_write ADDR HEX` / `ii_read ADDR LEN`: act as a leader addressing this
    emulator's follower side. They return `handled` (and `data`).
- grid and arc:
  - `grid_connect COLS ROWS [VARI]`, `arc_connect [ENCS]`, `monome_disconnect`
  - `grid_key X Y 0|1`, `arc_turn N DELTA`
  - `grid_leds` / `arc_leds` return `levels`: one hex digit per LED
- `nvram_load PATH` (before boot), `nvram_save PATH`
- `bus 0|1`: join the rack's i2c bus on fd 3 (used by the daemon; see `core/bus.c`).
- `info`, `quit`

teletype:

- before boot: `scene_load SLOT HEX`, `scene_select SLOT`
- `keys HOLD_MS FRAME...`: each 8-byte HID report (16 hex chars: modifiers, reserved,
  6 key codes) is applied and held for HOLD_MS
- `tr_in N 0|1` (inputs 1-8), `button front 0|1`
- `screen` returns `pixels` (128x64 hex digits). `screen_text` returns `lines`,
  decoded from pixels by matching the firmware font.
- `vars`, `scene_dump [live|SLOT]`
- state: `mode`, `tr_in`, `buttons`

ansible:

- `tr_in N 0|1` (inputs 1-2), `button key1|key2|front 0|1` (scanned every 50ms),
  `patch 1 0|1` (IN1 jack detect)
- `preset_dump` returns `json`. `preset_load HEX` (after boot) reads preset JSON into
  flash, as USB disk mode does; save nvram and boot a new emulator from it.
- state: `mode`, `connected`, `tr_in`, `in1_patched`, `leds`, `buttons`

CV volts are `value * 10 / 4096`.

## Adding a module

Add `modules/<name>/module.mk` and `module.c`:

- `module.mk` sets `MODULE_SOURCES`, `MODULE_MAIN` and `MODULE_CFLAGS`, plus any
  renames.
- `module.c` defines `emu_module_name` and the TR output pins, and implements the
  `module_*` hooks in `core/emu.h`.
