#!/bin/bash
# Build zlib (shared) against the HanOS musl sysroot. libpng and FreeType need
# it, and FreeType uses it to decode the color-emoji PNG glyph bitmaps.
set -e
. "$(dirname "$0")/../common.sh"

NAME=zlib-1.3.1
URL=https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.1

fetch_extract "$NAME" "$URL" zlib-1.3.1.tar.gz
cd "$SRC/$NAME"

CC="$PORTS/cc-dynamic" CFLAGS="-fPIC" ./configure --prefix=/usr --shared
make -j"$NPROC"

DEST="$BUILD/install-zlib"
rm -rf "$DEST"
make install DESTDIR="$DEST"

mkdir -p "$STAGE/lib/pkgconfig" "$STAGE/include"
cp -f "$DEST/usr/include/zlib.h" "$DEST/usr/include/zconf.h" "$STAGE/include/"
REAL="$DEST/usr/lib/libz.so.1.3.1"
"$STRIP" --strip-unneeded "$REAL"
for n in libz.so.1 libz.so; do cp -f "$REAL" "$STAGE/lib/$n"; done

cat > "$STAGE/lib/pkgconfig/zlib.pc" <<EOF
prefix=$STAGE
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.3.1
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF

rm -rf "$DEST"
echo "zlib: $STAGE/lib/libz.so.1"
