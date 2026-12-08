#!/bin/bash
# Build libpng (shared) against the HanOS musl sysroot. FreeType uses it to
# decode the PNG glyph bitmaps inside Noto Color Emoji. Compiled directly with
# the prebuilt configuration to avoid a full autotools cross build.
set -e
. "$(dirname "$0")/../common.sh"

NAME=libpng-1.6.43
URL=https://codeload.github.com/pnggroup/libpng/tar.gz/refs/tags/v1.6.43

fetch_extract "$NAME" "$URL" libpng-1.6.43.tar.gz
cd "$SRC/$NAME"

cp scripts/pnglibconf.h.prebuilt pnglibconf.h

SRCS="png.c pngerror.c pngget.c pngmem.c pngread.c pngrio.c pngrtran.c \
pngrutil.c pngset.c pngtrans.c pngwio.c pngwrite.c pngwtran.c pngwutil.c"

mkdir -p "$STAGE/lib/pkgconfig" "$STAGE/include"
"$PORTS/cc-dynamic" -I. -I"$STAGE/include" -fPIC -shared \
    -Wl,-soname,libpng16.so.16 $SRCS -L"$STAGE/lib" -lz \
    -o "$STAGE/lib/libpng16.so.16.43.0"
"$STRIP" --strip-unneeded "$STAGE/lib/libpng16.so.16.43.0"
for n in libpng16.so.16 libpng16.so; do
    cp -f "$STAGE/lib/libpng16.so.16.43.0" "$STAGE/lib/$n"
done
cp -f png.h pngconf.h pnglibconf.h "$STAGE/include/"

cat > "$STAGE/lib/pkgconfig/libpng16.pc" <<EOF
prefix=$STAGE
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: libpng
Description: PNG image library
Version: 1.6.43
Requires.private: zlib
Libs: -L\${libdir} -lpng16
Cflags: -I\${includedir}
EOF

echo "libpng: $STAGE/lib/libpng16.so.16"
