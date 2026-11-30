# Differential test findings

## Resolution log (phase 2)

- **A1 — fixed (emulator).** In a follower read the model raised NACK and
  EOSACC in the same status word. The ASF ISR reads SR once (which clears
  EOSACC), sees NACK, arms the EOSACC interrupt, and that interrupt never came;
  `stop()` never ran and TXRDY stayed enabled in the mask, so the next
  transaction became an interrupt storm. EOSACC now appears on the status read
  after the NACK, as the STOP condition does on hardware. All `ii_*` scenarios
  are clean now (`ans_ii_follower_tt`, `_kria`, `tt_ii_*`).
- **A4 (and most of A2/A3/A6/A7/T2) — fixed (emulator, harness contract).**
  Native `grid_connect`/`arc_connect`/`monome_disconnect` run the firmware's
  main loop until its event queue is empty, so the device is usable when the
  command returns. The AVR32 side only posted the event and processed it during
  the next `advance`, so every app started ~30 ms later than natively, which
  put kria's clock phase, the first internal tick before `patch 1 1` (A3), the
  key-held detection in the loop-mod gesture (A6), the blink phase (A7) and the
  grid-poll phase (T2) off by that much. The commands now run the firmware
  until `event_next` finds an empty queue (observed through a hook that reads
  the firmware's own `putIdx`/`getIdx`), taking 5 ms of virtual time versus
  native's 4. Ansible batch 1 went from 56 discrepancies to 22 (17/25
  scenarios fully clean); `inv_a4_boot_t` and both `inv_a6` runs are clean.
- **A3 — inherent (timer phase race).** After `patch 1 1`, kria's internal
  clock keeps ticking until the 50 ms key-poll timer notices the jack and sets
  `clock = &clock_null` (`handler_KriaTrNormal`). Natively the next internal
  tick (≈285 ms) comes before that poll, so the playhead advances once more;
  on the AVR32 the poll comes first. The two firmware timers start a few ms
  apart on the AVR32 (real init time) and simultaneously natively (init takes
  no virtual time), so their relative phase differs. Same race exists on
  hardware; neither side is wrong.
- **A5 — firmware bug, reported, not emulated away.** valgrind on the native
  emulator: `kria_set_tmul (ansible_grid.c:1630)` reads 17 bytes past a
  stack array when the time-mod key is held and a step key is pressed; the
  stray read later corrupts a function pointer (`read_serial_mext`). On AVR32
  the read hits ordinary RAM and the module survives. The AVR32 emulator
  behaves like the hardware here, which is the point; fix belongs in
  `ansible_grid.c`.
- **A8 — not a bug.** Both sides emit kria's 4 ms TR pulses every 720 ms; the
  AVR32 side gets one more pair into the window (0.2% tick difference, see T3).
- **T1 — build difference.** The native harness build stamps its own
  `GIT_VERSION` (`617c72ae`), the module Makefile stamps `v5.0.0 617C72A`.
  Comparisons mask screen line 6.
- **T3 — inherent, one open calibration point.** The firmware programs
  RC=468 on TC clock 60 MHz/128; the emulator resets the counter when it
  reaches RC, giving 1001.6 Hz (`advance 1000` → +1002 ticks). If the hardware
  counts RC+1 per period it is 999.5 Hz. The datasheet only says "RC Compare
  resets the counter"; a real unit settles it (e.g. metro `M 1000`, 100 beats:
  99.84 s vs 100.05 s). Either way native's exact 1 kHz is the idealisation.
  The 47 ms HID offset is poll phase and is unchanged by design.
- **ii_rx logging — fixed (emulator, logging convention).** Native logs an
  `ii_rx` entry for a read that no device answered (with the zeros the
  firmware's buffer keeps); the AVR32 side logged nothing on the NACK. It now
  logs the attempt with the length the ASF driver requested (read from its
  `twi_rx_nb_bytes`). `ops_fader`, `ops_disting`, `ops_telex_i`,
  `ops_ansible`, `ops_i2c2midi` logs now match.
- **A9 / arc values — inherent (poll grouping).** In levels/cycles, two
  `arc_turn` deltas sent within one 20 ms poll are applied together on one
  side and separately on the other, and the range clamping makes the sum
  order-dependent (e.g. 952 vs 960). Same mechanism as T2.
- **`ops_variables` TIME — inherent.** `X TIME` differs by the real init
  duration the AVR32 spends before `main()` (native boots in zero time).
- **Teletype batch 2 screens.** All 64 "screen" records are the version line
  (T1); every key binding in `docs/keys.md` produces identical screens.
- **T2 / random-grid residue — inherent (tick phase).** With relative times
  now matching to the ms, a key still registers one 20 ms grid poll later on
  the AVR32 side in the 9 s `inv_t2` script: the 0.2% tick difference has by
  then moved the poll phase ~18 ms relative to the `advance` boundaries. The
  same mechanism explains the remaining playhead/blink-phase differences in
  long ansible random runs. Resolves with the T3 calibration or by sampling
  tests after a settle period instead of at exact poll edges.

Native harness emulator vs this AVR32 emulator, driven with identical command
scripts by `tests/diff/diffrun.py` (runs in the `avr32-harness` lima VM, where
both binaries build). Raw records: `tests/diff/reports/*.jsonl`. Nothing here
has been corrected yet; each entry says which side is suspected and why.

Firmware under test: ansible `v3.2.0-ee28fb0` (rebuilt from HEAD of `main-ev`),
teletype `617c72a` (`scene-read-mode`).

## Ansible, batch 1 (25 scenarios, 1826 steps): 24 value, 32 timing

### A1. TWI follower transactions fail after the first getter — AVR32 emulator bug
- `ans_ii_follower_tt`: `ii_write 32 010001`, `010101`, `06000800`, `06011000`
  are handled by both. From `ii_write 32 8100` (II_GET|TR, a 2-byte write)
  on, every `ii_write`/`ii_read` returns `handled: false` on the AVR32 side.
  Native then has 174 log entries (TR pulses, CV slew) vs 4.
- `ans_ii_follower_kria`: in kria mode (follower address 0x28) even the first
  `ii_write 40 00` fails.
- Suspect: the follower state machine in `soc.c` (`soc_twi_slave_*`) — the
  sequence after a write that queues reply bytes, or the SVACC/RXRDY handshake
  when the ISR mask isn't SVACC-only. Native bypasses the TWI entirely
  (`process_ii` is called directly), so the comparison is firmware-ISR vs none.

### A2. Sequencer phase offsets — probably inherent, confirm against hardware
- kria: the bright playhead column in `grid_leds` is one step apart in
  `ans_app_switch_keys`, `ans_tr_in_clock`, `ans_random_grid_{0,1,5,6,7}`.
- arc levels/cycles: the first CV change after `arc_turn` is logged at
  225 ms (native) vs 206 ms (AVR32), and the offset persists.
- `ans_front_long_tt`: tt-mode grid display shifted one column.
- Suspect: clock/poll phase. Native ticks the firmware timers once per ms with
  zero execution time and handles grid input immediately; the AVR32 side has
  real latency (20 ms monome poll, interrupt timing) and its tick is 1001.6 Hz
  (TC RC=468 at 60 MHz/128). Neither side is "wrong" by construction; hardware
  behaviour decides. Low priority unless tests assert exact playhead columns.

### A3. External clock: first TR pulse one clock late — needs investigation
- `ans_tr_in_clock`: `patch 1 1`, then tr_in pulses every 250 ms. Native's
  first TR 1 rise is at 1125 ms, AVR32's at 1373 ms (one pulse later).
- Suspect: the first `tr_in 1` edge after `patch 1 1` isn't seen on the AVR32
  side (GPIO pin-change interrupt vs native's direct `kEventTr` post), or the
  normal-jack detection (B10) is sampled differently. Could also be a genuine
  firmware behaviour the native mock hides.

### A4. Boot timing offset
- Every grid scenario: `t` is 204 (native) vs 200 (AVR32) after `boot` +
  `advance 100` + `grid_connect` + `advance 100`. Native's `grid_connect`
  advances ~4 ms of virtual time internally; the AVR32 side doesn't.

### Clean
- `ans_boot`, `ans_grid_8x8_16x16`; all other value fields (mode, connected,
  tr, leds, buttons, ii_addr) agree everywhere.

## Ansible, batch 2 (12 generated scenarios, 573 steps): 6 value, 14 timing, 1 native crash

### A5. Native emulator crashes in `kria_mods_held` — firmware or native-mock issue, not AVR32
- Script: hold the TIME mod key (11,7) for 30 ms, press (4,0), release, then
  `advance 21`. The native `emu` process exits with no output on stderr
  (not the SIGFPE backtrace it prints for division by zero). The AVR32
  emulator continues normally and logs no exception either.
- Worth reproducing with the native harness alone; a crash in the mock points
  at either a firmware memory bug that the AVR32 (no MMU, writable flash
  region ignored) tolerates, or a mock limitation.

### A6. Loop-mod gesture ends with different loop endpoints — needs investigation
- `kria_mods_held` step 18: after holding LOOP mod (10,7) and pressing (2,3)
  then (9,3) as two separate presses, native shows the loop at columns 9-15,
  AVR32 at columns 2-7. Earlier (step 9), with the mod key just held, the
  AVR32 LEDs are one level brighter everywhere (3/7 vs 2/6).
- Suspect: key hold/poll timing. The firmware reads grid keys on a 20 ms poll
  and detects held keys by elapsed time; native processes each `grid_key` at
  once. The brightness difference suggests the AVR32 side had already entered
  the "key held" state when the LEDs were sampled. Kria's loop gesture depends
  on which keys are considered held together, so the two sides resolved the
  gesture differently.

### A7. Blink phase of the active page key (timing)
- `kria_page_trig` steps 21, 36, 58: only the bottom-row trigger key differs,
  native level 8 vs AVR32 level c — the subpage indicator blinks and the two
  sides are in opposite phases. Same class as A2.

### A8. Earthsea: two extra TR edges on the AVR32 side at the end of `es_patterns`
- Log: native 6 entries, AVR32 8 (an extra TR 1 rise/fall after the last key).
  Likely the gate timing relative to the final `advance`; needs a closer look.

### Unchanged
- Boot `t` 200 vs 204 (A4) in every scenario; `levels_cycles_detail` CV
  timing offsets of 19-32 ms (A2).

### Feature gaps (AVR32 side), not exercised by the scripts
- `preset_load` / `preset_dump` (ansible preset JSON into flash) are not
  implemented; the daemon's `prepareNvram` uses them. Doable the same way as
  teletype scenes (call the firmware's json reader/writer with host stubs).
- MIDI and USB disk mode are not emulated on either side.

## Ansible, batch 3 (18 generated scenarios, 2030 steps): 138 value, 66 timing

### A1 refined: follower fails on short writes
- `ii_kria_cmds`, `ii_mp_cmds`, `ii_es_cmds`, `tt_ii_all_setters_getters`: the
  first failing transaction is always a 1- or 2-byte write (`00`, `8100`,
  `81 00`-style getters); 3- and 4-byte setters are handled. After the first
  failure every following transaction fails too, so the follower state machine
  is left stuck. Native answers the getters with `1b1b` (the firmware's
  empty-queue marker), so the firmware itself has nothing queued there either.
- `tt_ii_all_setters_getters` also shows `t` 1200 vs 401 afterwards: the native
  `ii_*` path runs the main loop with time passing; the AVR32 side stops
  advancing once transactions fail. Consequence of A1.

### A9. Arc (levels/cycles): encoder effects land in different polls
- `arc_random_{0..3}`: after `arc_turn N d` + `advance 20`, one side has
  already applied the turn (CV changed, ring LEDs moved) and the other has
  not; with longer advances both agree. Logs then differ in interleaving
  order but mostly contain the same CV steps (142 vs 154 entries, first
  difference deep in the sequence).
- Suspect: the 20 ms monome poll phase. Native's `ftdi_read` is reached on
  the same tick schedule, but the AVR32 side also has real execution time, so
  a turn sent 1-2 ms before a poll lands in the next poll on one side only.
  Also: the AVR32 `ftdi_read` hook delivers up to 62 bytes per poll (the
  firmware's 64-byte buffer minus the two FTDI status bytes), native 64.

### A2 again
- `mp_random_*`, `es_random_*`, `ii_*_cmds`: playhead column phase in
  `grid_leds`; `mp_random_2` TR 3 rise at 764 vs 645 ms.

### Clean
- `boot_with_key_held`, `boot_front_held`, `boot_patched`,
  `kria_ext_clock_jitter` (40 jittered external clocks: identical TR/CV logs
  apart from the usual boot offset — the A3 "late first pulse" did not recur
  here, so it is not a systematic missed edge).

## Teletype, batch 3 — grid ops with a virtual grid (8 scenarios, 693 steps): 11 value, 1 screen, 1 timing

### T1. Version string differs — build difference, not emulation
- Screen line 6: native `TELETYPE 617c72ae`, AVR32 `TELETYPE v5.0.0 617C72A`.
  The native harness build generates its own `GIT_VERSION`; the AVR32 build
  uses the module Makefile's. Any screen comparison of that line must mask it.

### T2. Grid button group stays lit after a press on the AVR32 side — needs investigation
- `ttgrid_random_{0..3}`: after `G.BTN 2 8 0 8 4 0 0 9` (an 8x4 button block,
  type 0) and a press inside it, the AVR32 `grid_leds` show the whole block at
  level d while native shows it dark; the fader (`G.FDR 1 0 4 16 4 …`) and
  button group 1 agree. Reproducible in every random run at the first press in
  that block.
- Suspect: either the release event is processed one poll later on the AVR32
  side (momentary button still "down" when sampled), or a real behaviour
  difference in how the firmware sees the key-up through `ftdi_read` (the AVR32
  path parses the queued mext bytes exactly like the hardware would; native
  calls `monome_read_serial` directly). Check with a longer post-release advance.

### Clean
- `ttgrid_leds_ops` (all G.LED/G.REC/G.BTN/G.FDR/G.XYP drawing ops),
  `ttgrid_keys` (button/fader values read back by scripts),
  `ttgrid_visualizer_keys` (alt-g grid visualizer screens). The CV offset of
  19 ms in `ttgrid_script_triggers` is the A2/A9 poll-phase class.

## Teletype, batch 1 (32 scenarios, 1496 steps): 5 value, 7 timing, 10 screen

Values agree in every variable, math, pattern, Q/O, note-scale, control-flow,
error-handling, line-editing, help/history and scene scenario, including the
eight seeded random op sequences (76-98 steps each). The differences:

### T1 (again): version string on screen line 6 — all 10 "screen" records.

### T3. Typed commands take effect one HID poll (47 ms) later on the AVR32 side
- `tt_cv_tr_basic`, `tt_tr_time_pulses`, `tt_cv_slew`, `tt_delays`,
  `tt_ii_leader`: every log entry is 47-50 ms later than native, as a constant
  offset (not growing with time). Log contents are identical.
- Cause: key frames are held 50 ms and the firmware polls HID every 47 ms; the
  poll phase relative to the first frame differs between the two sides (native
  boots in zero virtual time, the AVR32 boot takes ~1.5 s), so the AVR32 side
  picks the frames up one poll later. The real tick rate matches: `advance
  1000` moves `t` by 1002 on both modules (TC period 468 counts at 60 MHz/128
  = 1001.6 Hz) versus exactly 1000 for native. Whether hardware counts RC or
  RC+1 per period decides between 1001.6 and 999.5 Hz; either way native's
  exact 1 kHz is the idealisation.

### T4. `tt_long_run_metro`: one metro period apart after 5 s
- M 20 metro with `A WRAP + A 1 0 24; CV 1 N A`: native CV 341 / TR 1 high,
  AVR32 CV 375 / TR 1 low at the snapshot; 481 vs 483 log entries. The
  snapshot falls at a different point of the 20 ms metro cycle (T3 offset plus
  the 0.2% tick difference over 5 s ≈ 57 ms ≈ 3 periods). Not a value bug.

### Random ops
- `tt_patterns` includes `P.SHUF`, so the final pattern differs (random
  sequences come from glibc `rand()` natively and newlib's on the AVR32).

## Final state after the resolution phase

Fixed in the emulator: A1 (TWI follower EOSACC), A4 and everything that hung
off it (connect/disconnect run the firmware to idle), ii_rx logging parity.

Firmware bug found: A5 (`kria_set_tmul`, out-of-bounds read; native crashes,
hardware and the AVR32 emulator survive).

Build difference: T1 (version string).

Inherent timing-model differences, all understood: timer-phase races (A3), the
0.2% tick (T3, RC vs RC+1 to be settled on hardware), poll grouping of grid
keys and encoder deltas (T2, A9, A2/A7 blink and playhead phase), TIME
including real init duration. Values agree wherever the firmware is sampled
away from a poll edge.

Per-campaign results with the fixed emulator are in
`tests/diff/reports/after-fixes/`: ansible batch 1 22 → with remaining items
all phase; batch 2 clean except the native crash and one arc timing record;
batch 3 clean except arc/mp/es phase. Teletype batch 3 clean except the
version line and random-grid poll phase. Teletype batches 1 and 2 rerun with
the final binary (`ttb1-*`, `ttb2-*`): batch 1 unchanged at 5 value / 7 timing
/ 10 screen (all T1/T3 class), batch 2 at 14 value / 4 timing / 64 screen
(version line and poll phase, as before).
