CC ?= cc
CFLAGS ?= -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-override-init
BUILD ?= build
# for isa-build: the docker-compatible CLI and the AVR32 toolchain image
CONTAINER_TOOL ?= docker
FIRMWARE_IMAGE ?= docker.io/dewb/monome-build

CORE_SRC := src/decode.c src/disasm.c src/bus.c src/cpu.c src/elf.c src/soc.c src/emu.c src/board_ansible.c src/board_teletype.c src/devices.c src/monome_dev.c src/dwarf.c src/rackbus.c
CORE_OBJ := $(CORE_SRC:%.c=$(BUILD)/%.o)

all: $(BUILD)/lsscheck $(BUILD)/avr32emu

$(BUILD)/avr32emu: $(BUILD)/src/main.o $(CORE_OBJ)
	$(CC) $(CFLAGS) -o $@ $^

src/opc_table.h: tools/gen_opc.py docs/binutils/avr32-opc.c docs/binutils/avr32-opc.h
	python3 -I tools/gen_opc.py

$(BUILD)/%.o: %.c src/opc_table.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

-include $(CORE_OBJ:.o=.d) $(BUILD)/src/main.d $(BUILD)/tools/lsscheck.d

$(BUILD)/lsscheck: $(BUILD)/tools/lsscheck.o $(CORE_OBJ)
	$(CC) $(CFLAGS) -o $@ $^

LSS_ANSIBLE ?= $(HOME)/repos/ansible-ev/src/ansible.lss
LSS_TELETYPE ?= $(HOME)/repos/teletype-ev/module/teletype.lss

check-decode: $(BUILD)/lsscheck
	$(BUILD)/lsscheck $(LSS_ANSIBLE)
	$(BUILD)/lsscheck $(LSS_TELETYPE)

ISA_ELFS := tests/isa/out/arith.elf tests/isa/out/float.elf tests/isa/out/builtins.elf

tests/isa/arith_gen.c: tests/isa/gen_arith.py
	python3 -I $<

# Builds the ISA tests with avr32-gcc inside the toolchain container.
isa-build: tests/isa/arith_gen.c
	$(CONTAINER_TOOL) run --rm -v $(CURDIR)/tests/isa:/target $(FIRMWARE_IMAGE) "make -s"

check-isa: $(BUILD)/avr32emu
	@for t in $(ISA_ELFS); do echo "== $$t"; $(BUILD)/avr32emu -c 400000000 $$t 2>/dev/null || exit 1; done

clean:
	rm -rf $(BUILD)

.PHONY: all check-decode isa-build check-isa clean
