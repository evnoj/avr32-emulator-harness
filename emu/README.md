# tt-emu

A native, headless build of the teletype firmware. `module/`, `src/` and the logic
parts of `libavr32/` are compiled unmodified against a mock of the AVR32 hardware
layer (`hw.c`, `mock/include/`), derived from
[monome-rack](https://github.com/Dewb/monome-rack)'s `firmware/mock_hardware` (GPL-2).

Most users should drive it through the harness (`harness/README.md`), not directly.

## Building

Linux only (GNU ld `--wrap`, `objcopy`). The harness daemon builds it inside the VM:

```
make -C harness/emu REPO=/path/to/worktree BUILD_DIR=/path/to/build
```

Build tricks that keep firmware sources untouched:

- `module/main.c`'s `main` is renamed to `firmware_main`, and its file-scope `mode`
  is renamed to `emu_main_mode` and made global, with `objcopy`.
- `event_post` is wrapped (`--wrap`) to count events dropped by a full queue.
- ragel output and `gitversion.c` are generated into the build dir.

## Execution model

- Time is virtual. `advance N` runs N 1ms ticks. Each tick fires the timer interrupt
  (`process_timers`, which runs timer callbacks like the CV slew/DAC update), then
  drains the event queue through the firmware's handlers.
- Inputs that raise interrupts on hardware (trigger inputs, front button) post their
  event and drain the queue immediately.
- Keyboard input goes through `hid_parse_frame` and the firmware's 47ms HID poll
  timer, so each report must be held at least 47ms.
- Before boot, flash is formatted (as on first run with the button held) unless an
  NVRAM image is loaded.
- `rand()` is seeded with 1.

## Protocol

One command per line on stdin; one JSON object per line on stdout. Every response
has `"ok"`; failures add `"error"`. Binary and text payloads are hex.

Before boot:

- `scene_load SLOT HEX` writes a scene (text format) into flash slot SLOT.
- `scene_select SLOT` picks the slot to boot into.
- `nvram_load PATH` loads a raw NVRAM image (from `nvram_save`).
- `boot` runs `initialize_module()` and connects the keyboard.

After boot:

- `advance MS`
- `keys HOLD_MS FRAME...` applies each 8-byte HID report (16 hex chars:
  modifiers, reserved, 6 key codes) and advances HOLD_MS after each.
- `tr_in N 0|1` sets trigger input N (1-8).
- `adc CH VALUE` sets raw 12-bit ADC values; CH 0 = IN, 1 = PARAM.
- `button 0|1` releases or presses the front button.
- `ii_response ADDR CMD HEX` sets the bytes an i2c read from ADDR returns, when
  the last message sent to ADDR started with CMD.

Observation:

- `state` returns `t` (ms), `mode`, `cv` (12-bit DAC values, CV 1-4), `tr`,
  `tr_in`, `adc`, `button`, `event_drops`, `log_seq`.
- `log SINCE [LIMIT]` returns output changes with sequence numbers from SINCE:
  `cv` (`ch` 0-3, `value`), `tr` (`ch`, `value`), `ii_tx` and `ii_rx` (`addr`,
  `data`). Up to 65536 entries are retained. `next` is where to continue.
- `screen` returns `pixels`: 128x64 hex digits (brightness 0-15), row-major.
- `screen_text` returns `lines`: the 8 text lines, decoded from pixels by matching
  the firmware font. Pixels that aren't text (cursor blocks, icons) are skipped.
- `vars` returns scene variables, mutes, script polarities and patterns.
- `scene_dump [live|SLOT]` returns the scene in text format.
- `nvram_save PATH`
- `info` returns build constants.
- `quit`

CV volts are `value * 10 / 4096`.
