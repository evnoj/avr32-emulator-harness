# TODO

## Firmware (teletype), latent, no symptom today

- Stack frames larger than the stack: `module/flash.c` `flash_prepare` has a
  19,948-byte frame and the USB disk read/write operations in
  `module/usb_disk_mode.c` have 19,724-byte frames, while the linker gives the
  stack 8 KB (`__stack_size__` in `libavr32/src/link_uc3b0512.lds`). On a
  fresh flash SP reaches 0x131B0, 11.8 KB below the stack region, inside the
  heap area, which only holds the OLED line buffers and USB descriptors far
  below. Harmless now; any growth of heap use or locals corrupts data silently.
  Either move the `scene_state_t` locals to static storage or raise
  `__stack_size__`.

## Emulator

- Integrate into the harness daemon (`~/repos/teletype-ev/harness/src/daemon.ts`
  backend switch, build the AVR32 ELF in the VM, spawn `avr32emu -s MODULE`).
- Ansible preset_load / preset_dump commands.
- MIDI and USB disk are not emulated.
- Calibrate the TC tick (RC vs RC+1, 1001.6 Hz vs 1 kHz) against hardware with
  a metro test.
- Speed: about 30 MIPS, half real time; `cpu_step` is the hot spot.
