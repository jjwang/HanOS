#!/bin/bash
# Fetch, build and stage the optional Linux packages for HanOS.
# Sources, build trees and the staged binaries live under 3rdparty/build/ports.
set -e

. "$(dirname "$0")/common.sh"

packages=${*:-bash coreutils grep sed tar make m4 gawk gzip patch diffutils python libffi expat wayland compositor}

mkdir -p "$STAGE/bin" "$SRC"

# Rebuild a package only when its script or a shared input changed. The stage
# directory is kept so unchanged packages stay in place.
for pkg in $packages; do
    script="$PORTS/packages/$pkg.sh"
    stamp="$BUILD/.pkg-$pkg"
    deps=""

    case "$pkg" in
        compositor)
            deps="$ROOT/userspace/compositor/compositor.c
$ROOT/userspace/compositor/wlclient.c
$ROOT/userspace/compositor/wltest.c
$ROOT/userspace/compositor/wlstd.c
$ROOT/userspace/compositor/terminal.c
$ROOT/userspace/compositor/minesweeper.c
$ROOT/userspace/include/evdev_ascii.h
$ROOT/userspace/runtime/sysfunc.c"
            ;;
    esac

    stale=0
    if [ ! -f "$stamp" ] || [ "$script" -nt "$stamp" ] \
        || [ "$PORTS/cc" -nt "$stamp" ] || [ "$PORTS/cc-dynamic" -nt "$stamp" ] \
        || [ "$PORTS/common.sh" -nt "$stamp" ]; then
        stale=1
    fi
    for dep in $deps; do
        [ "$dep" -nt "$stamp" ] && stale=1
    done

    if [ "$stale" = 0 ]; then
        echo "== $pkg (up to date) =="
        continue
    fi
    echo "== $pkg =="
    "$script"
    touch "$stamp"
done

touch "$BUILD/.installed"
echo "ports: $STAGE/bin"
