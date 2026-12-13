#!/bin/bash
# Build the Wayland compositor server against the ports stage.
set -e
. "$(dirname "$0")/../common.sh"

SRC="$ROOT/userspace/compositor"
"$PORTS/cc-dynamic" -I"$ROOT/userspace/include" -I"$ROOT/include" \
    -I"$STAGE/include" -I"$STAGE/include/freetype2" -L"$STAGE/lib" \
    "$SRC/compositor.c" "$SRC/xdg-shell-protocol.c" \
    "$SRC/xdg-decoration-protocol.c" "$SRC/viewporter-protocol.c" \
    "$SRC/hanos-appmenu-protocol.c" \
    "$ROOT/userspace/runtime/sysfunc.c" \
    "$STAGE/lib/libfreetype.a" -lpng16 -lz \
    -lwayland-server -lffi -o "$STAGE/bin/compositor"
"$STRIP" --strip-unneeded "$STAGE/bin/compositor"
echo "compositor: $STAGE/bin/compositor"

# Ship the Dock's PNG icon set (used at /usr/share/icons and /data), with the
# attribution and license that accompany the sourced icons.
if [ -d "$SRC/icons" ]; then
    mkdir -p "$STAGE/share/icons"
    cp -f "$SRC/icons/"* "$STAGE/share/icons/"
fi

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlclient.c" "$SRC/xdg-shell-protocol.c" "$SRC/hanos-appmenu-protocol.c" -lwayland-client -lffi -o "$STAGE/bin/wlclient"
"$STRIP" --strip-unneeded "$STAGE/bin/wlclient"
echo "wlclient: $STAGE/bin/wlclient"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wltest.c" -lwayland-client -lffi -o "$STAGE/bin/wltest"
"$STRIP" --strip-unneeded "$STAGE/bin/wltest"
echo "wltest: $STAGE/bin/wltest"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlsub.c" -lwayland-client -lffi -o "$STAGE/bin/wlsub"
"$STRIP" --strip-unneeded "$STAGE/bin/wlsub"
echo "wlsub: $STAGE/bin/wlsub"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlpop.c" "$SRC/xdg-shell-protocol.c" "$SRC/xdg-decoration-protocol.c" \
    "$SRC/viewporter-protocol.c" -lwayland-client -lffi -o "$STAGE/bin/wlpop"
"$STRIP" --strip-unneeded "$STAGE/bin/wlpop"
echo "wlpop: $STAGE/bin/wlpop"
