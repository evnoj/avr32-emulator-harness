# Teletype firmware bugs found in the AVR32 emulator

Firmware: `~/repos/teletype-ev` at commit 617c72a (2026-11-20), `module/teletype.elf`
as built in that worktree. Found on 2026-11-21 by running the real ELF in
`build/avr32emu -s teletype` with the bug probes enabled (`probe 1`, `probes`)
and driving it with `tests/bugs/hunt.py` (1060 scenarios: every documented op
with edge-case arguments, hand-written edge cases, malformed scene files, random
command lines, random key sequences). Reports: `tests/bugs/reports/run1.jsonl.gz`
(full campaign), `run2`–`run4` (gzipped) (reruns of repaired scenarios).

Every item below was reproduced in the emulator with a fresh boot. The
"hardware steps" are what I expect to reproduce it on a real module; the
"root cause" is from reading the firmware source, line numbers refer to the
commit above. Each "freeze" means the main loop stops forever: the screen stops
updating, the keyboard is dead, metro and delays stop; only a power cycle
recovers. On hardware a CPU exception lands in the firmware's exception vectors
(`libavr32/src/exception.S`), which are all `rjmp $`, so an exception is also a
freeze.

## Freezes (hard)

### 1. `WRAP` with a -32768 bound loops forever

- Hardware steps, live mode:
  - `A WRAP 32767 -32768 32767` (full range, value at the upper bound)
  - or `A WRAP 1 -32768 -32768` (confirmed on hardware 2026-11-29)
  - or `A WRAP 70 -32768 -32768` (confirmed on hardware)
- Expected: a value in the range. Observed: immediate freeze. `A WRAP 1 -32768
  32767` does not freeze (hardware and emulator agree): with the full range the
  loop only runs when the value is at or above the upper bound.
- Root cause: `src/ops/maths.c:600` `op_WRAP_get`. `c = b - a + 1` is an
  `int16_t`; for -32768..32767 it overflows to 0, so `while (i >= b) i -= c`
  never terminates. For a == b == -32768, `while (i >= a) i -= 1` is always
  true for any 16-bit `i` and wraps around forever. `WRP` is the same op.
- Emulator evidence: scenario `op_WRAP`; `tests/bugs/reports/run1.jsonl.gz` shows
  the main loop making no progress and the firmware's event queue overflowing
  with HID-timer events. Any range wider than 32767 also gives wrong (not
  frozen) results because `c` is truncated.

### 2. Turtle `@BOUNCE` with a zero-width or zero-height fence loops forever

- Hardware steps, live mode:
  - `@F 0 0 0 0`, `@BOUNCE 1`, `@STEP` (confirmed on hardware)
  - or `@F 5 5 5 5`, `@BOUNCE 1`, `@STEP`
  - or `@F 3 0 3 0`, `@BOUNCE 1`, `@STEP` (zero width only)
- Expected: turtle stays put. Observed: freeze on the `@STEP`.
- Root cause: `src/turtle.c:69` (`turtle_normalise_position`, bounce branch).
  The "wavefolder" `while (tp->x > f.x2 || tp->x < f.x1)` mirrors the position
  about the fence; when `x1 == x2` the position alternates between two values
  on either side, the `here.x == last.x` exit never fires, and the loop never
  ends. The speed also matters: with the default speed the first `@STEP` moves
  past the fence and triggers it.
- Emulator evidence: scenario `turtle_zero_frame`; isolated lines in
  `tests/bugs/reports/adhoc-turtle-bounce.txt` all reproduce, `@WRAP 1` and `@BUMP 1`
  with the same fence do not.

### 3. `PN.PREV` and `PN.REV` with an out-of-range pattern number read past RAM

- Hardware steps, live mode:
  - `PN.PREV 999` (confirmed on hardware)
  - `PN.PREV 999 5`
  - `PN.REV 999`
  - `PN.REV -32768`
- Expected: clamp to patterns 0-3 like every other `PN` op. Observed: a data
  bus error (exception 0x08 at `ss_get_pattern_idx` / `ss_get_pattern_val` /
  `ss_get_pattern_start`) and therefore a freeze. Small out-of-range values
  (`PN.PREV 4`, `PN.PREV -1`) do not crash but read and write neighbouring
  scene state (the delay table, the previous struct) instead of a pattern.
- Root cause: `src/ops/patterns.c:452` `p_prev_dec_i` normalises `pn`
  internally, but its callers `op_PN_PREV_get` (line 485) and
  `op_PN_PREV_set` (line 503) then use the raw `pn` for
  `ss_get_pattern_val` / `ss_set_pattern_val`. `op_PN_REV_get` (line 819)
  passes the raw `pn` to `ss_get_pattern_start/end` before `p_reverse`
  normalises it. All other `PN.*` ops were probed with 999 and are fine.
- Emulator evidence: scenarios `op_PN.PREV`, `op_PN.REV`; every `PN.*` op
  probed with 999 in `tests/bugs/reports/adhoc-pn-ops-999.txt`.

### 4. A scene file with a long pattern length smashes memory on `PN.RM`

- Hardware steps: write a scene text file to a USB stick whose `#P` section has
  a length row with a large value, e.g. the first row `0	0	32767	0`, load
  it (USB disk mode), then in live mode `PN.RM 2 0`.
- Expected: the file's length is clamped, or `P.RM` refuses. Observed: the
  removal loop copies ~64 KB of memory downwards through the whole scene state
  and the rest of RAM; the emulator then sees a storm of bus errors from
  `process_timers` (the soft-timer list was overwritten). On hardware: freeze
  or wildly corrupted state.
- Root cause: `src/scene_serialization.c:278` (`STATE_PATTERNS`) stores
  length / wrap / start / end with `ss_set_pattern_len` etc. without any
  range check (the `P.L` op clamps, the file reader does not), and
  `p_rm_get` at `src/ops/patterns.c:568` loops `for (i = idx; i < len; i++)`
  trusting `len`. `P.POP`, `P.NEXT`, `P.PREV`, `P.MIN`/`P.MAX`/`P.SHUF`/`P.REV`
  with the same file index out of the 64-entry array too (reads only).
- Emulator evidence: scenario `scene_pattern_len_neg`; line-by-line replay
  shows everything up to `PN.RM 1 0` surviving and `PN.RM 2 0` (pattern 2 has
  length 32767) killing the firmware.

## Memory corruption without a crash (observable wrong values)

### 5. `P.INS` on a full pattern writes one entry past the array

- Hardware steps, live mode:
  - `P.N 0`, `P.L 64`, `P 63 1234`, `PN.L 1 64`, `PN.I 1 0`
  - `P.INS 0 7`
  - `PN.I 1` → shows 1234 (expected 0; confirmed on hardware). `P 0` shows 7 as intended.
- Root cause: `src/ops/patterns.c:523` `p_ins_get` shifts with
  `for (i = len; i > idx; i--) set(i, get(i - 1))`; with `len == 64` the first
  store is to `val[64]`, which is the next pattern's `idx` field
  (`scene_pattern_t` ends with `val[64]`). For pattern 3 it is the first word
  of the delay table (`scene_delay_t.commands`).
- Emulator evidence: scenario `pat_ins_full` (A = 1234).

### 6. `P.RM` on a full pattern reads one entry past the array

- Hardware steps, live mode:
  - `P.N 0`, `P.L 64`, `PN.L 1 64`, `PN.I 1 42`, `P 63 5`
  - `P.RM 0`
  - `P 63` → shows 42 (expected 0; confirmed on hardware): the next pattern's index was copied in.
- Root cause: `p_rm_get` loop `for (i = idx; i < len; i++) set(i, get(i + 1))`
  reads `val[64]` when `len == 64`.
- Emulator evidence: scenario `pat_rm_full` (A = 42).

### 7. `P.PREV` on an empty wrapping pattern sets the index to -1; `P.HERE` then overwrites `P.END`

- Hardware steps, live mode:
  - `P.L 0`, `P.WRAP 1`, `P.END 9`
  - `P.PREV`
  - `P.I` → shows -1
  - `P.HERE 5`, then `P.END` → shows 5 (expected 9; confirmed on hardware)
- Also `PN.L 3 0`, `PN.WRAP 3 1`, `PN.PREV 3`, `PN.I 3` → -1.
- Root cause: `p_prev_dec_i` (`src/ops/patterns.c:452`): with `len == 0` and
  wrap on, `idx = len - 1 = -1` is stored by `ss_set_pattern_idx` unchecked
  (the `P.I` setter clamps, this path does not). `val[-1]` is the `end` field.
  `P.HERE`/`P.NEXT`/tracker display then use index -1.
- Emulator evidence: scenarios `pat_prev_empty`, `pat_prev_empty_pn`.

### 8. Scene file with 65 pattern value rows writes `val[64]`

- Hardware steps: scene text file whose `#P` section has the 4 header rows and
  then 65 or more value rows, e.g. `7	7	7	7` repeated 66 times; load it, then
  `PN.I 1`, `PN.I 2`, `PN.I 3` → all show 7 (expected 0).
- Root cause: `src/scene_serialization.c:304` `if (l > 68) s = -1;` runs after
  the row with `l == 68` has already been stored at `ss_set_pattern_val(b,
  l - 4 = 64, ...)`. One row too many is accepted.
- Emulator evidence: scenario `scene_pattern_65_rows`.

## Wrong results, no corruption

### 9. `Q.I` truncates its index to 8 bits

- Hardware steps, live mode: `Q.N 64`, `Q.I 300 5`, `Q.I 44` → 5; `Q.I 191 8`,
  `Q.I 0` → 8 (both confirmed on hardware).
- Expected (docs): index clamped to 0-63, i.e. slot 63. Observed: 300 → slot
  44 (300 mod 256), 191 → -65 → clamped to slot 0.
- Root cause: `src/ops/queue.c:503` and `:512` read the index into an
  `int8_t` before clamping.

### 10. `SCENE`, `SCENE.G`, `SCENE.P` with an out-of-range number store it anyway

- Hardware steps, live mode: `SCENE -1`, then `SCENE` → -1; `SCENE 40`,
  `SCENE` → 40. No scene is loaded, but the variable (shown in the live
  dashboard and used by `SCENE` getters) now holds an impossible slot.
- Root cause: `src/ops/controlflow.c:267` sets `ss->variables.scene = scene`
  before `tele_scene()` (`module/main.c:1259`) rejects `i >= SCENE_SLOTS`.

### 11. `DEL.G` divides by zero

- Hardware steps, live mode: `DEL.G 4 100 1 0: TR.P 1` (denominator 0).
- Observed in the emulator: a division by zero inside `mod_DEL_G_func`
  (`src/ops/delay.c:134`, `delay_time = (delay_time * num) / denom`). AVR32
  `divs` by zero does not trap, the quotient is unspecified, so the later
  delays get arbitrary times. On hardware expect the four pulses at odd
  spacings rather than a geometric series; not a crash.

### 12. Pattern header values from a scene file are not clamped

- Hardware steps: scene file with `#P` header rows such as length `-5`, wrap
  `-1`, start `-100`, end `32767`; load it and use `P.NEXT`, `P.PREV`,
  `P.HERE`, `P.MIN`, `P.MAX`.
- Observed: no crash with these particular values but the ops operate on
  indices outside 0-63 (`P.PREV` → -32768 displayed, `P.MIN`/`P.MAX` return
  100 from a 64-entry pattern). This is the benign side of item 4: the same
  missing validation in `deserialize_scene`.

## Dropped after hardware review (2026-11-29)

Three further observations (keys held under the 47 ms HID poll are dropped,
long loops stall the UI and drop events, the grid visualizer swallows typing)
were judged not bugs and removed. The latent oversized stack frames
(`flash_prepare`, USB disk operations) are recorded in `TODO.md`.

## Documentation mismatches seen at runtime

Lines typed exactly as the `docs/ops/*.toml` prototype describes were rejected
by the firmware's parser:

- `ANS.A` is documented as taking no arguments; `ANS.A -32768` → NOT ENOUGH
  PARAMS (the firmware op takes 2).
- `KR.DIR`: `A KR.DIR` → NOT ENOUGH PARAMS (firmware takes 1).
- `Q.SUM -32768` → TOO MANY PARAMS (documented `prototype_set`, the op has no
  setter).
- `SC.CV.SET x`, `TI.IN.SCALE x`, `TO.CV x` → NOT ENOUGH PARAMS (firmware takes
  2 each).

## Things that looked like bugs and were not

- `A`, `B`, `C`, `D` default to 1, 2, 3, 4 after boot; several of my
  expectations assumed 0 (`loop_reverse`, `nested_pre`, `rand_zero_ranges`).
- A failed command stays in the line editor ("MOVE LEFT: ANS.A" and the line
  is kept), so subsequent typing appends to it. Hunt scenarios now clear the
  line (`ctrl-e`, `ctrl-u`) before each command.
- The 629 "MOVE LEFT" parse messages in the campaign are my generator asking
  non-returning ops for a value (`A KR.RES 1 1`).
- The line editor caps a line at 30 characters and ignores further typing;
  paste of a longer clipboard clears the line (`line_editor_set`). Correct
  behaviour, just surprising.

## How to rerun

```
make
python3 tests/bugs/hunt.py --elf ~/repos/teletype-ev/module/teletype.elf \
    --out tests/bugs/reports/run.jsonl --jobs 10            # full campaign, ~1 h
python3 tests/bugs/hunt.py --elf ... --out /dev/stdout --group targeted --only 'pat_|turtle'
```

Each record has `findings` (kind: fault / hang / stall / stack / queue /
dead_keys / value / parse / error), the `probes` snapshot, `vars`, and the
exact emulator commands (`steps`). `probe 1` after `boot` enables continue-on-
exception so a crash is recorded with PC, symbol and address instead of
stopping; `probes` prints the counters.
