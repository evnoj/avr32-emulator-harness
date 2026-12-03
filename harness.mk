# Make rules for a firmware repo that uses this harness. Include it from the
# repo's makefile after setting HARNESS_DIR if the harness isn't at ./harness:
#
#   include harness/harness.mk
#
# Targets:
#   harness-image    build the harness image from this checkout
#   harness-native   compile HARNESS_SRC for the native backend, into
#                    HARNESS_ARTIFACTS/HARNESS_MODULE.native
#   harness-down     stop this checkout's harness container
#
# Nothing here knows how to build the firmware's own ELF; that is the repo's
# job (see README.md, "What the harness needs").

# the docker-compatible CLI to run containers with (docker, podman, nerdctl)
CONTAINER_TOOL ?= docker
HARNESS_DIR ?= harness
# where built artifacts go; the harness mounts this directory read-only
HARNESS_ARTIFACTS ?= build/harness
# firmware source tree and module (teletype, ansible) for harness-native
HARNESS_SRC ?= .
HARNESS_MODULE ?= $(error set HARNESS_MODULE to teletype or ansible)
# version string compiled into the native binary
HARNESS_VERSION ?= native

# The id of the image built from this checkout. The harness client reads it to
# know which image to run, so two checkouts on different harness versions never
# share a container.
HARNESS_IMAGE_FILE := $(HARNESS_ARTIFACTS)/.image
HARNESS_IMAGE_SOURCES := $(HARNESS_DIR)/Containerfile $(HARNESS_DIR)/.containerignore \
	$(shell find $(HARNESS_DIR)/container $(HARNESS_DIR)/src $(HARNESS_DIR)/emu $(HARNESS_DIR)/avr32emu/src -type f \
		-not -path '*/build/*')

$(HARNESS_IMAGE_FILE): $(HARNESS_IMAGE_SOURCES)
	@mkdir -p $(HARNESS_ARTIFACTS)
	$(CONTAINER_TOOL) build --iidfile $@.tmp -f $(HARNESS_DIR)/Containerfile $(HARNESS_DIR)
	@# a tag named after the id: the id is what identifies the image, but an
	@# untagged image is fair game for "image prune"
	@$(CONTAINER_TOOL) tag "$$(cat $@.tmp)" "avr32-harness:$$(cut -d: -f2 $@.tmp | cut -c1-12)"
	@mv $@.tmp $@

harness-image: $(HARNESS_IMAGE_FILE)

# always runs: make inside the container decides what is out of date
harness-native: $(HARNESS_IMAGE_FILE)
	$(CONTAINER_TOOL) run --rm \
		-v "$(abspath $(HARNESS_SRC))":/src:ro \
		-v "$(abspath $(HARNESS_ARTIFACTS))":/out \
		"$$(cat $(HARNESS_IMAGE_FILE))" build-native $(HARNESS_MODULE) GIT_VERSION="$(HARNESS_VERSION)"

harness-down:
	@node $(HARNESS_DIR)/bin/avr32-harness.js down --artifacts "$(HARNESS_ARTIFACTS)" || true

.PHONY: harness-image harness-native harness-down
