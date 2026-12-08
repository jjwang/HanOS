#!/bin/bash
# Build FreeType (static) against the HanOS musl sysroot, with zlib and libpng
# so it can decode PNG color-emoji glyph bitmaps.
#
# Notes on the cross build:
# - The git-tag tarball ships only `configure.raw`; run `autogen.sh` first.
# - The toplevel make wants the `dlg` logging submodule; it is only used when
#   FT_DEBUG_LOGGING is on, so stub it out.
# - -nostdinc hides the compiler intrinsic headers (emmintrin.h) that ftgrays.c
#   includes for SSE2; add the cross gcc include directory.
set -e
. "$(dirname "$0")/../common.sh"

NAME=freetype-VER-2-13-2
URL=https://codeload.github.com/freetype/freetype/tar.gz/refs/tags/VER-2-13-2

fetch_extract "$NAME" "$URL" freetype-VER-2-13-2.tar.gz
cd "$SRC/$NAME"

./autogen.sh >/dev/null 2>&1

# Stub the dlg logging submodule (unused without FT_DEBUG_LOGGING).
mkdir -p subprojects/dlg/include/dlg subprojects/dlg/src/dlg src/dlg include/dlg
: > subprojects/dlg/include/dlg/output.h
: > subprojects/dlg/include/dlg/dlg.h
: > subprojects/dlg/src/dlg/dlg.c
sed -i 's#^\tgit --git-dir=$(TOP_DIR) submodule init#\t@true#; s#^\tgit --git-dir=$(TOP_DIR) submodule update#\t@true#' builds/toplevel.mk

GINC=$(x86_64-elf-gcc -print-file-name=include)
export CPPFLAGS="-I$STAGE/include -isystem $GINC"
export LDFLAGS="-L$STAGE/lib"
export PKG_CONFIG_PATH="$STAGE/lib/pkgconfig"

CC="$PORTS/cc-dynamic" \
    ./configure --host=x86_64-elf --build=x86_64-pc-linux-gnu --prefix=/usr \
    --with-zlib=yes --with-png=yes --with-brotli=no --with-bzip2=no \
    --with-harfbuzz=no --enable-static --disable-shared
make -j"$NPROC"

DEST="$BUILD/install-freetype"
rm -rf "$DEST"
make install DESTDIR="$DEST"

mkdir -p "$STAGE/lib" "$STAGE/include/freetype2"
"$STRIP" --strip-unneeded "$DEST/usr/lib/libfreetype.a" 2>/dev/null || true
cp -f "$DEST/usr/lib/libfreetype.a" "$STAGE/lib/libfreetype.a"
cp -a "$DEST/usr/include/freetype2/." "$STAGE/include/freetype2/"
if [ -f "$DEST/usr/lib/pkgconfig/freetype2.pc" ]; then
    cp -f "$DEST/usr/lib/pkgconfig/freetype2.pc" "$STAGE/lib/pkgconfig/freetype2.pc"
fi

rm -rf "$DEST"
echo "freetype: $STAGE/lib/libfreetype.a"
