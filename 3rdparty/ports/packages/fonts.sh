#!/bin/bash
# Fetch the open-source UI and monospace fonts and stage them under share/fonts
# so the image build packages them at /usr/share/fonts.
#   Inter          - Apple-like UI / Latin (SIL OFL)
#   JetBrains Mono - monospace terminal grid (SIL OFL)
# The Chinese (Noto Sans SC) and color-emoji (Noto Color Emoji) fonts are NOT
# placed in the initrd: they are large and a 58 MB initrd stalled the bootloader
# on the slow USB boot disk. Install them on a data partition instead. The
# console and compositor fall back cleanly when those faces are absent.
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

cp -f "$DL/Inter.ttf" "$DEST/Inter.ttf"
cp -f "$DL/JetBrainsMono.ttf" "$DEST/JetBrainsMono.ttf"

echo "fonts: $(ls -1 "$DEST" | tr '\n' ' ')"
