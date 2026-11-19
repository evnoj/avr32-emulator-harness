# ansible's sources define globals in headers, relying on common symbols
MODULE_CFLAGS := -fcommon \
	-I$(REPO)/libavr32/conf/trilogy \
	-I$(REPO)/libavr32/src/json \
	-I$(REPO)/libavr32/src/json/jsmn \
	-I$(REPO)/src

MODULE_MAIN := $(REPO)/src/main.c
# the clock function pointer global would shadow libc's clock()
MODULE_RENAMES := clock=ansible_clock

MODULE_SOURCES := \
	$(filter-out $(REPO)/src/ansible_usb_disk.c $(REPO)/src/gitversion.c, $(wildcard $(REPO)/src/*.c)) \
	$(addprefix $(REPO)/libavr32/src/, arp.c dac.c events.c timers.c util.c random.c \
		music.c midi_common.c notes.c monome.c libfixmath/fix16.c \
		json/encoding.c json/serdes.c json/jsmn/jsmn.c) \
	$(wildcard $(REPO)/libavr32/src/euclidean/*.c)

MODULE_GEN_SOURCES := $(BUILD_DIR)/gen/gitversion.c

$(BUILD_DIR)/gen/gitversion.c: FORCE
	@mkdir -p $(@D)
	@echo 'const char git_version[] = "$(GIT_VERSION)";' > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

# f (nvram_data_t, a const struct) lives in .flash_nvram and is written through
# casts by flashc. Make the section writable, and compile main.c, where f is
# defined, without const: otherwise gcc folds reads of the zero-initialized f to
# constants (avr32-gcc 4.4 doesn't).
MODULE_MAIN_OBJCOPY := --set-section-flags .flash_nvram=alloc,load,contents,data
MODULE_MAIN_CFLAGS := -Dconst=
