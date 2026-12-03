# avr32emu

An instruction-level emulator of the AT32UC3B0512 that runs the real
`teletype.elf` and `ansible.elf` produced by the AVR32 toolchain. It is the
harness's second backend, next to the native mock in `../emu/`: an instance
started from a `MODULE.elf` artifact runs here. Same stdin/stdout line protocol, same rack bus on fd 3, so the
daemon, CLI and library drive either one.

What it models: the AVR32A core (every opcode in the binutils tables, flag and
event semantics checked against the architecture manual, see `QUESTIONS.md`),
the UC3B peripherals the firmware uses (INTC, PM, FLASHC, GPIO, TC, SPI, USART,
TWI leader and follower, ADC), and the boards: teletype's OLED, AD7923 and DAC
on SPI, HID keyboard, scene serializer; ansible's DAC chain, keys, jack detect,
presets. Grid and arc are virtual mext devices delivered through the firmware's
own FTDI driver. Time is virtual and deterministic; the firmware's own timer
interrupt ticks at the rate it programs (1001.6 Hz, see below).

## Building

```
make                      # build/avr32emu, build/lsscheck
```

The harness image compiles `src/*.c` into one binary (`../Containerfile`); it
doesn't depend on the firmware, so that happens once.

Plain C11, no dependencies. Builds on macOS and Linux. The decoder table
`src/opc_table.h` is generated from `docs/binutils/avr32-opc.{c,h}` by
`tools/gen_opc.py` (python 3, no packages).

## Running

```
build/avr32emu -s teletype path/to/teletype.elf   # harness protocol on stdin/stdout
build/avr32emu -s ansible  path/to/ansible.elf
build/avr32emu -s auto     path/to/firmware.elf   # module from the ELF's symbols
```

The ELF must be the firmware's own build (`module/teletype.elf`,
`src/ansible.elf`), with symbols; DWARF debug info is needed for `vars`,
`scene_*` and `preset_*`. Other options: `-c CYCLES` run headless for a cycle
budget (used by the ISA tests), `-t` instruction trace to stderr. Firmware debug
prints (USART) go to stderr.

## Protocol

The core and module commands of `../emu/README.md` are implemented with the
same replies (`hello`, `boot`, `advance`, `follow`, `state`, `log`, `adc`, `ii_*`,
`nvram_*`, `bus`, `quit`; teletype `keys`, `tr_in`, `button`, `screen`,
`screen_text`, `vars`, `scene_load`, `scene_select`, `scene_dump`, `info`;
ansible `tr_in`, `button`, `patch`, `preset_load`, `preset_dump`, `info`;
grid and arc `grid_connect`, `arc_connect`, `monome_disconnect`, `grid_key`,
`arc_turn`, `grid_leds`, `arc_leds`). Differences and additions:

- `keys 0 FRAME...` holds each HID report until the firmware's 47 ms keyboard
  poll has consumed it, then releases; this is the fastest reliable hold.
  `keys N ...` holds for N ms as in the native mock.
- `probe 1` enables the bug probes; `probes` reports them: CPU exceptions
  (recorded with PC, symbol and faulting address, then skipped instead of
  stopping), NULL-page accesses, divisions by zero, the stack watermark against
  the linker's stack region, firmware event-queue overflows, the longest
  main-loop iteration and interrupt. Without probes an exception stops the
  emulator with an error on the next command, as the hardware would freeze.
- Debug: `cpu` (registers to stderr), `read VAR.FIELD[IDX]` and `type STRUCT`
  (DWARF), `sym ADDR`.
- `scene_load`/`scene_select` must come before `boot` (they format flash with
  the firmware's own `flash_prepare`). `preset_load` comes after `boot`, as in
  the native mock, and the daemon then saves nvram and boots a new emulator
  from it.
- `tests/diff/diffrun.py` and `DISCREPANCIES.md` describe runs made with both
  emulators side by side in the harness's former lima VM; the method works
  anywhere both binaries exist, e.g. inside the harness container.

Environment variables for debugging: `EMU_OLED_DEBUG`, `EMU_TWI_DEBUG`,
`EMU_MONOME_DEBUG`, `EMU_SCENE_DEBUG`.

## Layout

- `src/decode.c`, `src/disasm.c`, `src/opc_table.h`: decoder (objdump-identical
  disassembly, `tools/lsscheck.c` diffs it against a `.lss` listing).
- `src/cpu.c`: core, exceptions and interrupts, cycle model, hooks, probes.
- `src/bus.c`, `src/soc.c`: memory map and peripherals.
- `src/emu.c`: boot, virtual time, logging, injected firmware calls
  (`emu_call`), host stubs (`emu_host_fn`: a scratch address that runs a C
  callback when the firmware calls it), DWARF variable access, the command loop.
- `src/board_teletype.c`, `src/board_ansible.c`, `src/devices.c`,
  `src/monome_dev.c`, `src/rackbus.c`: boards, SPI devices, grid/arc, rack bus.
- `src/elf.c`, `src/dwarf.c`: loader, symbols, DWARF 2 types.
- `tests/isa/`: AVR32 self-tests built with the firmware toolchain
  (`make isa-build` runs the `dewb/monome-build` toolchain container with
  `$CONTAINER_TOOL`; `make check-isa` runs them). `make check-decode`
  diffs the decoder against the firmware listings.
- `tests/diff/diffrun.py`: differential runs against the native mock (run it where both
  binaries exist); findings in `DISCREPANCIES.md`.
- `tests/bugs/hunt.py`: the teletype bug hunt; findings in `BUGS.md`.
- `docs/`: text extractions of the Atmel manuals (doc32000 architecture,
  doc32002 UC technical reference, doc32059 UC3B datasheet), the UC3B register
  maps, the binutils opcode tables. The PDFs and a toolchain copy are
  gitignored.

## Fidelity

Verified: decoder against both firmware listings (123k instructions), ISA
self-tests, flag semantics against the manual, and about 13k differential steps
against the native mock (values agree wherever the firmware is sampled away
from a poll edge, `DISCREPANCIES.md`). What differs from the native mock, and
is right here:

- Boot takes the firmware's real init time (about 1.5 s virtual) and
  `TIME` reflects it.
- The tick is 1001.6 Hz (TC RC=468 at 60 MHz/128). Whether the hardware counts
  RC or RC+1 per period is the one open calibration point (`TODO.md`).
- Inputs are seen at the firmware's polls (47 ms HID, 20 ms grid/arc, 50 ms
  keys), so a key or grid press sent a millisecond before a poll lands one
  poll later than it does natively.
- Interrupts preempt main-loop code and code takes time, so long scripts
  stall the UI and drop events as on hardware.

Not emulated: USB disk mode, MIDI. Speed is about half real time (30 MIPS).
