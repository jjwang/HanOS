#!/bin/bash
# Fetch the open-source UI, CJK and (optionally) emoji fonts and stage them
# under share/fonts so the image build packages them at /usr/share/fonts.
#   Inter          - Apple-like UI / Latin (SIL OFL)
#   JetBrains Mono - monospace terminal grid (SIL OFL)
#   Noto Sans SC   - Simplified Chinese, subset to GB2312 to keep the initrd
#                    small (the full font is ~18 MB)
# Noto Color Emoji is not installed: it is ~25 MB, its CBDT bitmaps do not
# shrink when subset, and a 58 MB initrd stalled the bootloader on a slow USB
# disk. The console falls back cleanly when the emoji face is absent.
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
}

get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/inter/Inter%5Bopsz,wght%5D.ttf" Inter.ttf
get "https://cdn.jsdelivr.net/gh/google/fonts@main/ofl/jetbrainsmono/JetBrainsMono%5Bwght%5D.ttf" JetBrainsMono.ttf
get "https://raw.githubusercontent.com/google/fonts/main/ofl/notosanssc/NotoSansSC%5Bwght%5D.ttf" NotoSansSC.ttf

cp -f "$DL/Inter.ttf" "$DEST/Inter.ttf"
cp -f "$DL/JetBrainsMono.ttf" "$DEST/JetBrainsMono.ttf"

# Subset the CJK font when fonttools is available; otherwise ship it whole.
if command -v pyftsubset >/dev/null 2>&1; then
    python3 - > /tmp/hanos-gb2312.txt <<'PY'
chars = set()
ranges = list(range(0x20, 0x7f)) + list(range(0x4e00, 0x9fff + 1)) \
    + list(range(0x3000, 0x303f + 1)) + list(range(0xff00, 0xffef + 1)) \
    + list(range(0x2000, 0x206f + 1))
for cp in ranges:
    try:
        chr(cp).encode('gb2312')
        chars.add(chr(cp))
    except Exception:
        pass
for cp in list(range(0x20, 0x7f)) + list(range(0x3000, 0x303f + 1)) \
        + list(range(0xff00, 0xffef + 1)):
    chars.add(chr(cp))
print(''.join(sorted(chars)), end='')
PY
    pyftsubset "$DL/NotoSansSC.ttf" --text-file=/tmp/hanos-gb2312.txt \
        --layout-features='*' --drop-tables+=DSIG \
        --output-file="$DEST/NotoSansSC.ttf"
    rm -f /tmp/hanos-gb2312.txt
else
    echo "fonts: pyftsubset missing; shipping full Noto Sans SC (~18 MB)" >&2
    cp -f "$DL/NotoSansSC.ttf" "$DEST/NotoSansSC.ttf"
fi

echo "fonts: $(ls -1 "$DEST" | tr '\n' ' ')"
