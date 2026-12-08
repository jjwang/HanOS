#!/bin/bash
# Fetch the open-source UI, CJK and color-emoji fonts and stage them under
# share/fonts so the image build can package them at /usr/share/fonts.
#   Inter            - Apple-like UI / Latin (SIL OFL)
#   Noto Sans SC     - Simplified Chinese (SIL OFL)
#   Noto Color Emoji - color emoji (SIL OFL)
set -e
. "$(dirname "$0")/../common.sh"

DEST="$STAGE/share/fonts"
mkdir -p "$DEST" "$DL"

get() {
    local url="$1" file="$2"
    if [ ! -f "$DL/$file" ]; then
        curl -fL --retry 5 --retry-delay 2 --retry-connrefused \
            -o "$DL/$file.part" "$url"
        mv "$DL/$file.part" "$DL/$file"
    fi
    cp -f "$DL/$file" "$DEST/$file"
}

get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/inter/Inter%5Bopsz,wght%5D.ttf" Inter.ttf
get "https://raw.githubusercontent.com/google/fonts/main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf" NotoSansSC.ttf
get "https://raw.githubusercontent.com/google/fonts/main/ofl/notocoloremoji/NotoColorEmoji-Regular.ttf" NotoColorEmoji.ttf
get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/jetbrainsmono/JetBrainsMono%5Bwght%5D.ttf" JetBrainsMono.ttf

echo "fonts: $(ls -1 "$DEST" | tr '\n' ' ')"
