#!/bin/bash
# Build the Wayland compositor server against the ports stage.
set -e
. "$(dirname "$0")/../common.sh"

SRC="$ROOT/userspace/compositor"
"$PORTS/cc-dynamic" -I"$ROOT/userspace/include" -I"$ROOT/include" \
    -I"$STAGE/include" -I"$STAGE/include/freetype2" -L"$STAGE/lib" \
    -DHANOS_VERSION=\"$(sh "$ROOT/scripts/version.sh")\" \
    "$SRC/compositor.c" "$SRC/xdg-shell-protocol.c" \
    "$SRC/xdg-decoration-protocol.c" "$SRC/viewporter-protocol.c" \
    "$SRC/hanos-appmenu-protocol.c" \
    "$ROOT/userspace/runtime/sysfunc.c" \
    "$ROOT/userspace/runtime/passwd.c" \
    "$ROOT/userspace/runtime/sha256.c" \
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

if [ -d "$SRC/wallpapers" ]; then
    mkdir -p "$STAGE/share/wallpapers"
    cp -f "$SRC/wallpapers/"* "$STAGE/share/wallpapers/"
fi

VTERM="$ROOT/3rdparty/build/libvterm"
if [ ! -f "$VTERM/src/vterm.c" ]; then
    make -C "$ROOT/userspace" ../3rdparty/build/libvterm/.fetched
fi
if [ ! -f "$VTERM/src/encoding/uk.inc" ]; then
    perl -CSD "$VTERM/tbl2inc_c.pl" "$VTERM/src/encoding/uk.tbl" \
        > "$VTERM/src/encoding/uk.inc"
fi
if [ ! -f "$VTERM/src/encoding/DECdrawing.inc" ]; then
    perl -CSD "$VTERM/tbl2inc_c.pl" "$VTERM/src/encoding/DECdrawing.tbl" \
        > "$VTERM/src/encoding/DECdrawing.inc"
fi
"$PORTS/cc-dynamic" -I"$ROOT/userspace/include" -I"$ROOT/userspace/servers" \
    -I"$ROOT/include" -I"$STAGE/include" -I"$STAGE/include/freetype2" \
    -I"$VTERM/include" -I"$VTERM" -I"$VTERM/src" -L"$STAGE/lib" \
    "$SRC/terminal.c" "$SRC/xdg-shell-protocol.c" "$SRC/hanos-appmenu-protocol.c" \
    "$VTERM/src/vterm.c" "$VTERM/src/state.c" "$VTERM/src/parser.c" \
    "$VTERM/src/pen.c" "$VTERM/src/screen.c" "$VTERM/src/encoding.c" \
    "$VTERM/src/keyboard.c" "$VTERM/src/mouse.c" "$VTERM/src/unicode.c" \
    "$ROOT/userspace/runtime/sysfunc.c" \
    "$STAGE/lib/libfreetype.a" -lpng16 -lz -lwayland-client -lffi \
    -o "$STAGE/bin/terminal"
"$STRIP" --strip-unneeded "$STAGE/bin/terminal"
echo "terminal: $STAGE/bin/terminal"

"$PORTS/cc-dynamic" -I"$ROOT/userspace/include" -I"$ROOT/userspace/servers" \
    -I"$ROOT/include" -I"$STAGE/include" -I"$STAGE/include/freetype2" \
    -L"$STAGE/lib" \
    "$SRC/minesweeper.c" "$SRC/xdg-shell-protocol.c" "$SRC/hanos-appmenu-protocol.c" \
    "$ROOT/userspace/runtime/sysfunc.c" "$STAGE/lib/libfreetype.a" -lpng16 -lz \
    -lwayland-client -lffi -o "$STAGE/bin/minesweeper"
"$STRIP" --strip-unneeded "$STAGE/bin/minesweeper"
echo "minesweeper: $STAGE/bin/minesweeper"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlclient.c" "$SRC/xdg-shell-protocol.c" "$SRC/hanos-appmenu-protocol.c" -lwayland-client -lffi -o "$STAGE/bin/wlclient"
"$STRIP" --strip-unneeded "$STAGE/bin/wlclient"
echo "wlclient: $STAGE/bin/wlclient"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wltest.c" -lwayland-client -lffi -o "$STAGE/bin/wltest"
"$STRIP" --strip-unneeded "$STAGE/bin/wltest"
echo "wltest: $STAGE/bin/wltest"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlstd.c" "$SRC/xdg-shell-protocol.c" \
    -lwayland-client -lffi -o "$STAGE/bin/wlstd"
"$STRIP" --strip-unneeded "$STAGE/bin/wlstd"
echo "wlstd: $STAGE/bin/wlstd"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlsub.c" -lwayland-client -lffi -o "$STAGE/bin/wlsub"
"$STRIP" --strip-unneeded "$STAGE/bin/wlsub"
echo "wlsub: $STAGE/bin/wlsub"

"$PORTS/cc-dynamic" -I"$STAGE/include" -L"$STAGE/lib" \
    "$SRC/wlpop.c" "$SRC/xdg-shell-protocol.c" "$SRC/xdg-decoration-protocol.c" \
    "$SRC/viewporter-protocol.c" -lwayland-client -lffi -o "$STAGE/bin/wlpop"
"$STRIP" --strip-unneeded "$STAGE/bin/wlpop"
echo "wlpop: $STAGE/bin/wlpop"
