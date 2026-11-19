# Builds tt-emu, a native headless build of the teletype firmware.
# Linux only (uses GNU ld --wrap and objcopy). Normally run inside the harness VM.
#
#   make BUILD_DIR=/path/to/build
#
# Variables: REPO (firmware repo root), BUILD_DIR (output dir), EXTRA_CFLAGS.

EMU_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
REPO ?= $(abspath $(EMU_DIR)/../..)
BUILD_DIR ?= $(EMU_DIR)/build
RAGEL ?= ragel
OBJCOPY ?= objcopy

GIT_VERSION := $(shell git -C $(REPO) describe --tags --always --dirty 2>/dev/null || echo unknown)

CFLAGS := -std=gnu99 -O2 -g -fno-common \
	-Wall -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function \
	-Wno-unused-but-set-variable -Wno-missing-braces -Wno-char-subscripts \
	-Wno-pointer-sign -Wno-address-of-packed-member -Wno-format-truncation \
	-Werror=implicit-function-declaration \
	-D__AVR32_UC3B0512__ -DARCH_AVR32=1 -DTELETYPE_EMU \
	-I$(EMU_DIR) \
	-I$(EMU_DIR)/mock/include \
	-I$(REPO)/libavr32/src \
	-I$(REPO)/libavr32/src/usb/hid \
	-I$(REPO)/libavr32/src/usb/midi \
	-I$(REPO)/libavr32/src/usb/ftdi \
	-I$(REPO)/libavr32/src/usb/cdc \
	-I$(REPO)/libavr32/conf \
	-I$(REPO)/libavr32/conf/teletype \
	-I$(REPO)/libavr32/asf/common/services/usb \
	-I$(REPO)/libavr32/asf/common/services/usb/uhc \
	-I$(REPO)/libavr32/asf/common/services/usb/class/hid \
	-I$(REPO)/src \
	-I$(REPO)/src/ops \
	-I$(REPO)/module \
	-I$(REPO) \
	$(EXTRA_CFLAGS)

LDFLAGS := -Wl,--wrap=event_post -lm

FIRMWARE_SOURCES := \
	$(filter-out $(REPO)/src/match_token.c $(REPO)/src/scanner.c, $(wildcard $(REPO)/src/*.c)) \
	$(wildcard $(REPO)/src/ops/*.c) \
	$(filter-out $(REPO)/module/usb_disk_mode.c $(REPO)/module/gitversion.c, $(wildcard $(REPO)/module/*.c)) \
	$(addprefix $(REPO)/libavr32/src/, events.c timers.c util.c font.c kbd.c region.c \
		random.c music.c midi_common.c monome.c usb/hid/hid.c) \
	$(wildcard $(REPO)/libavr32/src/euclidean/*.c)

EMU_SOURCES := $(wildcard $(EMU_DIR)/*.c)

GEN_SOURCES := $(BUILD_DIR)/gen/match_token.c $(BUILD_DIR)/gen/scanner.c $(BUILD_DIR)/gen/gitversion.c

obj = $(BUILD_DIR)/obj/$(subst $(REPO)/,repo/,$(subst $(EMU_DIR)/,emu/,$(subst $(BUILD_DIR)/,,$(1:.c=.o))))
OBJECTS := $(foreach s,$(FIRMWARE_SOURCES) $(EMU_SOURCES) $(GEN_SOURCES),$(call obj,$(s)))
MAIN_OBJ := $(call obj,$(REPO)/module/main.c)

TARGET := $(BUILD_DIR)/tt-emu

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) -o $@ $^ $(LDFLAGS)

define compile_rule
$(call obj,$(1)): $(1)
	@mkdir -p $$(@D)
	$$(CC) $$(CFLAGS) -MMD -MP -c -o $$@ $$<
endef
$(foreach s,$(filter-out $(REPO)/module/main.c,$(FIRMWARE_SOURCES)) $(EMU_SOURCES) $(GEN_SOURCES),$(eval $(call compile_rule,$(s))))

# expose file-scope statics of module/main.c to the emulator without patching it
$(MAIN_OBJ): $(REPO)/module/main.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -MMD -MP -MF $(@:.o=.d) -MT $@ -c -o $@.tmp.o $<
	$(OBJCOPY) --redefine-sym mode=emu_main_mode --redefine-sym main=firmware_main $@.tmp.o
	$(OBJCOPY) --globalize-symbol=emu_main_mode $@.tmp.o $@
	@rm -f $@.tmp.o

$(BUILD_DIR)/gen/match_token.c: $(REPO)/src/match_token.rl
	@mkdir -p $(@D)
	$(RAGEL) -C -G2 $< -o $@

$(BUILD_DIR)/gen/scanner.c: $(REPO)/src/scanner.rl
	@mkdir -p $(@D)
	$(RAGEL) -C -G2 $< -o $@

$(BUILD_DIR)/gen/gitversion.c: FORCE
	@mkdir -p $(@D)
	@echo 'const char *git_version = "$(GIT_VERSION)";' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

FORCE:

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all clean FORCE

-include $(OBJECTS:.o=.d)
