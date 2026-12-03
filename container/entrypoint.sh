#!/bin/sh
# Entry point of the harness image (see ../Containerfile).
set -eu

# Runs a command as the owner of a mounted directory, so files written there
# belong to whoever owns it on the host. A rootful runtime shows the host
# user's ids, and we switch to them; a rootless one shows root, which the
# runtime maps back to the host user, and we stay as we are.
as_owner_of() {
    dir=$1
    shift
    owner=$(stat -c %u:%g "$dir")
    if [ "$(id -u)" = 0 ] && [ "$owner" != 0:0 ]; then
        exec setpriv --reuid="${owner%:*}" --regid="${owner#*:}" --clear-groups env HOME=/tmp "$@"
    fi
    exec "$@"
}

cmd=${1:-daemon}
[ $# -gt 0 ] && shift

case "$cmd" in
daemon)
    exec node /opt/harness/src/daemon.ts "$@"
    ;;
build-native)
    module=${1:?usage: build-native MODULE [VAR=value...]}
    shift
    [ -d /src ] || { echo "build-native: mount the firmware sources at /src" >&2; exit 2; }
    [ -d /out ] || { echo "build-native: mount the output directory at /out" >&2; exit 2; }
    # objects stay in /out/native/MODULE so the next build is incremental
    as_owner_of /out sh -c '
        module=$1; shift
        make -C /opt/harness/emu MODULE="$module" REPO=/src BUILD_DIR="/out/native/$module" -j"$(nproc)" -s "$@" &&
        cp -f "/out/native/$module/emu" "/out/$module.native.tmp" &&
        mv -f "/out/$module.native.tmp" "/out/$module.native"
    ' build-native "$module" "$@"
    ;;
*)
    echo "unknown command: $cmd (daemon, build-native)" >&2
    exit 2
    ;;
esac
