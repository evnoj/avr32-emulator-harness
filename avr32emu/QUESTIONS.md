# Semantics notes

Everything below was checked against the AVR32 Architecture Manual (doc32000,
rev D) and the AT32UC3B datasheet (doc32059) on 2026-11-21; `docs/*.txt` are
the pdftotext extractions. Items the firmware itself had already settled are
marked (fw).

## Confirmed and implemented

- Event entry on AVR32A (UC3): interrupts push R8, R9, R10, R11, R12, LR, PC,
  SR in that order (SR at sp[0]); exceptions and NMI push only PC and SR and set
  both EM and GM. `rete` pops accordingly and clears L. (fw: ASF comment)
- Return address: interrupts, bus errors, breakpoint → first non-completed
  instruction; other exceptions → the offending instruction.
- INTn entry sets I0M..InM. Reset SR: M=001, GM=1, EM=1, I0M-I3M=0.
- Shifts: C = last bit shifted out; a shift amount of 0 clears C.
- `abs`, `brev`, `cbr`, `com`: Z only. `sbr`: Z=0. `bld`: C=Z=bit (fw).
  `cast*`, `bfextu`, `bfexts`, `bfins`: N, Z, C=RES[31]. `clz`: Z=(Rd==0),
  C=(Rd==32). `tst`, `and/or/eor` (incl. h/l immediates): N, Z.
- `adc`/`sbc`/`acr`/`scr`/`cpc`: Z = Z_old & (result == 0).
- `cp.b`/`cp.h`: flags at 8/16-bit width.
- `ret{cond}` and `popm`/`ldm` loading PC: flags as `cp r12, 0` (fw for N/Z).
- `sub sp, imm`: flags updated like any sub (OP2 = imm << 2).
- Conditional ALU forms: no flags (fw). `subf{cond}`: flags when taken.
- `satsub.w`/`satadd.w`: V = overflow, N/Z of saturated result, C = 0, Q sticky.
  `sats`/`satu`/`satrnds`: bp5 == 0 → no saturation; Q sticky.
- `stcond`: Z = L. `mul*`, `mac*`, `div*`, `max`, `min`, `mov*`, `sr{cond}`,
  loads/stores: no flags.
- Register lists: ascending memory holds PC, LR, SP, R12, R11 ... R0.
  `pushm`/`stm --Rp` push R0 first; `popm`/`ldm` pop PC first.
- `ld.d`/`st.d`: Rd+1 (high) at the lower address (fw).
- `lddsp`/`stdsp`: SP & ~3. `lddpc`: PC & ~3.
- Misaligned halfword/word data access → Data Address exception; only `ld.d`/
  `st.d` need (and get) word alignment (doc32059 §6.3.5).
- `breakpoint` with no debugger attached: nop (fw: newlib `_init_argv`).

## Still approximate

- `divs`/`divu` by zero: no exception (manual), result unspecified; emulator
  writes quotient 0, remainder = dividend, and logs a warning.
- Cycle costs follow the AVR32UC Technical Reference (doc32002 ch. 8): 1 per
  instruction; loads/stores 1 (+1 wait state for flash data); ld.d/st.d 2;
  ldm/stm 1+n, popm/pushm 2+n, +2 when PC is loaded; rcall/icall/mcall 4;
  br/rjmp/ret 1 (+1 flash fetch on a taken change of flow); ALU write to PC +2;
  mulu.d/muls.d 2; mac 2; macu.d/macs.d 3; divs/divu 35 (revision 1);
  mtsr SR and ssrf/csrf of SR[31:16] 3; rete 5 (exception) / 12 (interrupt).
  Not modelled: HSB arbitration, PDCA traffic, the accumulator cache.
