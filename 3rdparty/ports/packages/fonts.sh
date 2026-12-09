#!/bin/bash
# Fetch the open-source fonts, stage them under share/fonts. The image build
# copies this tree to the /data partition (usr/share/fonts); the initrd takes
# only Inter and JetBrains Mono (cp in GNUmakefile). The Chinese and color-emoji
# fonts are large, so they stay on /data and are loaded lazily at run time.
#   Inter            - Apple-like UI / Latin (SIL OFL)
#   JetBrains Mono   - monospace terminal grid (SIL OFL)
#   Noto Sans SC     - Simplified Chinese, full font (~17.7 MB) (SIL OFL)
set -e
. "$(dirname "$0")/../common.sh"

DEST="$STAGE/share/fonts"
rm -rf "$DEST"
mkdir -p "$DEST" "$DL"

get() {
    local url="$1" file="$2"
    if [ ! -f "$DL/$file" ]; then
        curl -fL --retry 5 --retry-delay 2 --retry-connrefused \
            -o "$DL/$file.part" "$url"
        mv "$DL/$file.part" "$DL/$file"
    fi
}

get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/inter/Inter%5Bopsz,wght%5D.ttf" Inter.ttf
get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/jetbrainsmono/JetBrainsMono%5Bwght%5D.ttf" JetBrainsMono.ttf
get "https://raw.githubusercontent.com/google/fonts/main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf" NotoSansSC.ttf

cp -f "$DL/Inter.ttf" "$DEST/Inter.ttf"
cp -f "$DL/JetBrainsMono.ttf" "$DEST/JetBrainsMono.ttf"

if command -v fonttools >/dev/null 2>&1; then
    # Complete glyph coverage, instanced to static (no fvar): the variable font
    # crashed the FreeType rasterizer at run time. ~10.6 MB.
    fonttools varLib.instancer "$DL/NotoSansSC.ttf" wght=400 \
        -o "$DEST/NotoSansSC.ttf"
else
    cp -f "$DL/NotoSansSC.ttf" "$DEST/NotoSansSC.ttf"
fi

echo "fonts: $(ls -1 "$DEST" | tr '\n' ' ')"
