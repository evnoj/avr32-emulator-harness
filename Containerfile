# The harness image: everything needed to run emulated modules, and the
# toolchain to build the native backend's binary from firmware sources.
#
#   daemon                      serve the harness RPC (see src/daemon.ts);
#                               artifacts are expected at /artifacts
#   build-native MODULE [VAR=value...]
#                               compile the firmware sources mounted at /src
#                               for the native backend, into /out
#
# Built by harness.mk; the image id, not a tag, identifies a harness version.
FROM docker.io/library/ubuntu:24.04

ARG NODE_VERSION=v24.11.0

# build-essential, ragel: the native backend compiles firmware sources (GNU ld
# --wrap, objcopy; teletype's scanner is ragel). valgrind: the perf layer.
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      build-essential ragel valgrind curl xz-utils ca-certificates \
 && rm -rf /var/lib/apt/lists/*

RUN curl -fsSL "https://nodejs.org/dist/${NODE_VERSION}/node-${NODE_VERSION}-linux-x64.tar.xz" \
      | tar -xJ -C /opt --no-same-owner \
 && mv "/opt/node-${NODE_VERSION}-linux-x64" /opt/node \
 && ln -s /opt/node/bin/node /usr/local/bin/node

# the AVR32 emulator doesn't depend on the firmware, so it is built once here
COPY avr32emu/src /opt/harness/avr32emu/src
RUN mkdir -p /opt/harness/bin \
 && cc -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wno-override-init \
      -o /opt/harness/bin/avr32emu /opt/harness/avr32emu/src/*.c

COPY emu /opt/harness/emu
COPY src /opt/harness/src
COPY container/entrypoint.sh /opt/harness/entrypoint.sh

EXPOSE 7000
ENTRYPOINT ["/opt/harness/entrypoint.sh"]
CMD ["daemon"]
