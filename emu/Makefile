# Builds an emulator: a native, headless build of a libavr32 based module's
# firmware against mock hardware. Linux only (GNU ld --wrap, objcopy); normally
# run inside the harness VM.
#
#   make MODULE=teletype REPO=/path/to/firmware BUILD_DIR=/path/to/build
#
# Variables: MODULE (emu/modules/<name>), REPO (firmware repo root), BUILD_DIR,
# GIT_VERSION, EXTRA_CFLAGS.

EMU_DIR := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
MODULE ?= $(error MODULE is required)
REPO ?= $(error REPO is required)
BUILD_DIR ?= $(EMU_DIR)/build/$(MODULE)
OBJCOPY ?= objcopy
MODULE_DIR := $(EMU_DIR)/modules/$(MODULE)

GIT_VERSION ?= $(shell git -C $(REPO) describe --tags --always --dirty 2>/dev/null || echo unknown)

CFLAGS := -std=gnu99 -O2 -g -fno-pie \
	-Wall -Wno-unused-parameter -Wno-unused-variable -Wno-unused-function \
	-Wno-unused-but-set-variable -Wno-missing-braces -Wno-char-subscripts \
	-Wno-pointer-sign -Wno-address-of-packed-member -Wno-format-truncation \
	-Werror=implicit-function-declaration \
	-D__AVR32_UC3B0512__ -DARCH_AVR32=1 -DAVR32_EMU \
	-I$(EMU_DIR)/core \
	-I$(MODULE_DIR) \
	-I$(EMU_DIR)/mock/include \
	-I$(REPO)/libavr32/src \
	-I$(REPO)/libavr32/src/usb/hid \
	-I$(REPO)/libavr32/src/usb/midi \
	-I$(REPO)/libavr32/src/usb/ftdi \
	-I$(REPO)/libavr32/src/usb/cdc \
	-I$(REPO)/libavr32/conf \
	-I$(REPO)/libavr32/asf/common/services/usb \
	-I$(REPO)/libavr32/asf/common/services/usb/uhc \
	-I$(REPO)/libavr32/asf/common/services/usb/class/hid

# fixed addresses (no-pie): firmware stores function pointers in flash, so nvram
# images saved by one run must be valid in the next
LDFLAGS := -no-pie -rdynamic -Wl,--wrap=event_post -Wl,--wrap=event_next -lm

# the module sets: MODULE_SOURCES (firmware .c files), MODULE_MAIN (the one with
# main()), MODULE_CFLAGS, and optionally MODULE_GEN_SOURCES (with rules),
# MODULE_MAIN_SYMBOLS (old=new renames in MODULE_MAIN, made global),
# MODULE_MAIN_OBJCOPY (more objcopy flags for MODULE_MAIN), MODULE_MAIN_CFLAGS
# (extra flags for compiling MODULE_MAIN) and MODULE_RENAMES
# (old=new renames in all firmware objects)
.DEFAULT_GOAL := all
include $(MODULE_DIR)/module.mk

CFLAGS += $(MODULE_CFLAGS) $(EXTRA_CFLAGS)

EMU_SOURCES := $(wildcard $(EMU_DIR)/core/*.c) $(wildcard $(MODULE_DIR)/*.c)
FIRMWARE_SOURCES := $(MODULE_SOURCES) $(MODULE_GEN_SOURCES)

obj = $(BUILD_DIR)/obj/$(subst $(REPO)/,repo/,$(subst $(EMU_DIR)/,emu/,$(subst $(BUILD_DIR)/,,$(1:.c=.o))))
OBJECTS := $(foreach s,$(FIRMWARE_SOURCES) $(EMU_SOURCES),$(call obj,$(s)))
MAIN_OBJ := $(call obj,$(MODULE_MAIN))

RENAME_FLAGS := $(foreach r,$(MODULE_RENAMES),--redefine-sym $(r))
MAIN_FLAGS := --redefine-sym main=firmware_main $(foreach r,$(MODULE_MAIN_SYMBOLS),--redefine-sym $(r)) \
	$(MODULE_MAIN_OBJCOPY)
MAIN_GLOBALS := $(foreach r,$(MODULE_MAIN_SYMBOLS),--globalize-symbol=$(lastword $(subst =, ,$(r))))

TARGET := $(BUILD_DIR)/emu

# rebuild everything when compiler flags change
FLAGS_STAMP := $(BUILD_DIR)/flags
FLAGS_TEXT := $(CC) $(CFLAGS) $(MODULE_MAIN_CFLAGS) $(RENAME_FLAGS) $(MAIN_FLAGS) $(MAIN_GLOBALS)
$(shell mkdir -p $(BUILD_DIR) && (echo '$(FLAGS_TEXT)' | cmp -s - $(FLAGS_STAMP) || echo '$(FLAGS_TEXT)' > $(FLAGS_STAMP)))

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) -o $@ $^ $(LDFLAGS)

define emu_rule
$(call obj,$(1)): $(1) $(FLAGS_STAMP)
	@mkdir -p $$(@D)
	$$(CC) $$(CFLAGS) -MMD -MP -c -o $$@ $$<
endef

# firmware objects may need symbols renamed; main() becomes firmware_main()
define firmware_rule
$(call obj,$(1)): $(1) $(FLAGS_STAMP)
	@mkdir -p $$(@D)
	$$(CC) $$(CFLAGS) $$(if $$(filter $$@,$$(MAIN_OBJ)),$$(MODULE_MAIN_CFLAGS)) -MMD -MP -MF $$(@:.o=.d) -MT $$@ -c -o $$@.tmp.o $$<
	$$(OBJCOPY) $$(RENAME_FLAGS) $$(if $$(filter $$@,$$(MAIN_OBJ)),$$(MAIN_FLAGS)) $$@.tmp.o
	$$(if $$(and $$(filter $$@,$$(MAIN_OBJ)),$$(MAIN_GLOBALS)),$$(OBJCOPY) $$(MAIN_GLOBALS) $$@.tmp.o)
	@mv $$@.tmp.o $$@
endef

$(foreach s,$(EMU_SOURCES),$(eval $(call emu_rule,$(s))))
$(foreach s,$(FIRMWARE_SOURCES),$(eval $(call firmware_rule,$(s))))

FORCE:

clean:
	rm -rf $(BUILD_DIR)

.PHONY: all clean FORCE

-include $(OBJECTS:.o=.d)
