#!/bin/bash
# Build large-code-model STATIC zlib/libpng/freetype for the base servers
# (console, gpu), which are linked with -mcmodel=large. The ports libraries are
# -mcmodel=small and cannot be linked there. Sources come from the ports build
# trees; headers from the ports stage.
set -e
. "$(dirname "$0")/common.sh"

OUT="$BUILD/base-fonts"
SRCROOT="$SRC"
fetch_extract zlib-1.3.1 "https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.1" zlib-1.3.1.tar.gz
fetch_extract libpng-1.6.43 "https://codeload.github.com/pnggroup/libpng/tar.gz/refs/tags/v1.6.43" libpng-1.6.43.tar.gz
fetch_extract freetype-VER-2-13-2 "https://codeload.github.com/freetype/freetype/tar.gz/refs/tags/VER-2-13-2" freetype-VER-2-13-2.tar.gz
rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/include"

# --- zlib (large static) ---
Z="$SRCROOT/zlib-1.3.1"
mkdir -p "$OUT/zlib"
( cd "$Z"
  for f in adler32 crc32 deflate inflate trees zutil compress uncompr gzlib gzclose gzread gzwrite inffast inftrees; do
      "$PORTS/cc" -c -O2 "$f.c" -o "$OUT/zlib/$f.o"
  done
  x86_64-elf-ar rcs "$OUT/lib/libz.a" "$OUT"/zlib/*.o
  x86_64-elf-ranlib "$OUT/lib/libz.a"
)
cp -f "$Z/zlib.h" "$Z/zconf.h" "$OUT/include/"

# --- libpng (large static) ---
PNG="$SRCROOT/libpng-1.6.43"
mkdir -p "$OUT/png"
( cd "$PNG"
  [ -f pnglibconf.h ] || cp scripts/pnglibconf.h.prebuilt pnglibconf.h
  for f in png pngerror pngget pngmem pngread pngrio pngrtran pngrutil \
           pngset pngtrans pngwio pngwrite pngwtran pngwutil; do
      "$PORTS/cc" -c -O2 -I. -I"$OUT/include" -I"$STAGE/include" "$f.c" -o "$OUT/png/$f.o"
  done
  x86_64-elf-ar rcs "$OUT/lib/libpng.a" "$OUT"/png/*.o
  x86_64-elf-ranlib "$OUT/lib/libpng.a"
)
cp -f "$PNG/png.h" "$PNG/pngconf.h" "$PNG/pnglibconf.h" "$OUT/include/"

# --- freetype (large static) ---
FT="$SRCROOT/freetype-VER-2-13-2"
GINC=$(x86_64-elf-gcc -print-file-name=include)
( cd "$FT"
  # dlg logging submodule is unused; stub and disable the git fetch.
  mkdir -p subprojects/dlg/include/dlg subprojects/dlg/src/dlg src/dlg include/dlg
  : > subprojects/dlg/include/dlg/output.h
  : > subprojects/dlg/include/dlg/dlg.h
  : > subprojects/dlg/src/dlg/dlg.c
  sed -i 's#^\tgit --git-dir=$(TOP_DIR) submodule init#\t@true#; s#^\tgit --git-dir=$(TOP_DIR) submodule update#\t@true#' builds/toplevel.mk
  [ -f builds/unix/configure ] || ./autogen.sh >/dev/null 2>&1
  export CPPFLAGS="-I$OUT/include -I$STAGE/include -isystem $GINC"
  export LDFLAGS="-L$OUT/lib"
  export LIBPNG_CFLAGS="-I$OUT/include"
  export LIBPNG_LIBS="-L$OUT/lib -lpng -lz"
  export PKG_CONFIG_PATH="$STAGE/lib/pkgconfig"
  CC="$PORTS/cc" ./configure --host=x86_64-elf --build=x86_64-pc-linux-gnu \
      --prefix=/usr --with-zlib=yes --with-png=yes --with-brotli=no \
      --with-bzip2=no --with-harfbuzz=no --enable-static --disable-shared
  make clean >/dev/null 2>&1 || true
  make -j"$NPROC"
)
cp -f "$FT/objs/.libs/libfreetype.a" "$OUT/lib/libfreetype.a"
mkdir -p "$OUT/include/freetype2"
cp -a "$FT/include/." "$OUT/include/freetype2/"

echo "base-fonts: $OUT/lib/{libz,libpng,libfreetype}.a"
