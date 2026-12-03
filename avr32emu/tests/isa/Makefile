# Builds ISA tests with the avr32 toolchain. Run inside the dewb/monome-build
# container (see ../../Makefile `isa-build`).
CC := avr32-gcc
CFLAGS := -mpart=uc3b0512 -std=gnu99 -O2 -g -fno-strict-aliasing -ffreestanding -fno-builtin-memcpy -Wall -Wno-unused-function
LDFLAGS := -nostartfiles -nostdlib -Wl,-T,link.ld -Wl,--gc-sections

TESTS := arith float builtins
ELFS := $(TESTS:%=out/%.elf)

all: $(ELFS)

out/arith.elf: arith_gen.c
out/float.elf: float.c
out/builtins.elf: builtins.c

out/%.elf: crt.S link.ld testport.h
	@mkdir -p out
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ crt.S $(filter %.c,$^) -lgcc
	avr32-objdump -d $@ > $(@:.elf=.lss)

clean:
	rm -rf out
