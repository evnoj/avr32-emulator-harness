RAGEL ?= ragel

MODULE_CFLAGS := -fno-common \
	-I$(REPO)/libavr32/conf/teletype \
	-I$(REPO)/src \
	-I$(REPO)/src/ops \
	-I$(REPO)/module \
	-I$(REPO)

MODULE_MAIN := $(REPO)/module/main.c
# expose the current mode for the state command
MODULE_MAIN_SYMBOLS := mode=emu_main_mode

MODULE_SOURCES := \
	$(filter-out $(REPO)/src/match_token.c $(REPO)/src/scanner.c, $(wildcard $(REPO)/src/*.c)) \
	$(wildcard $(REPO)/src/ops/*.c) \
	$(filter-out $(REPO)/module/usb_disk_mode.c $(REPO)/module/gitversion.c, $(wildcard $(REPO)/module/*.c)) \
	$(addprefix $(REPO)/libavr32/src/, events.c timers.c util.c font.c kbd.c region.c \
		random.c music.c midi_common.c monome.c usb/hid/hid.c) \
	$(wildcard $(REPO)/libavr32/src/euclidean/*.c)

MODULE_GEN_SOURCES := $(BUILD_DIR)/gen/match_token.c $(BUILD_DIR)/gen/scanner.c $(BUILD_DIR)/gen/gitversion.c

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
