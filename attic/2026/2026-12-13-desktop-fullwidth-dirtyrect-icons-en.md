# 2026-12-13: Full-Width Gen9 Desktop, Dirty-Rectangle Composition, Yaru Icons

## Overview

- Gen9 desktop fills the screen: full-width chrome sprite, hardware rain, a centred four-fifths terminal.
- The scan-out composes only damaged rectangles.
- Dock icons come from the Ubuntu Yaru set, with their licence.
- The menu bar and window title bar paint opaque for sharp text.
- Exec reports an I/O error when `/data` cannot be read.

## Full-width Gen9 desktop

- A full-width Gen9 sprite garbled while the 1088-wide centred sprite worked.
- Root cause: the sprite scan-out stride was 64-byte aligned but not 256-byte aligned; `1366*4` rounds to 5504, the 1088 sprite gave 4352, which is 256-aligned.
- Fix: allocate the sprite scan-out buffers with a 256-byte aligned stride. The visible width stays 1366; only the row pitch grows.
- The console keeps the centred four-fifths grid; the rain shows in the margins and behind the bars.
- The console status bar leaves the desktop; the compositor menu bar owns the top edge.
- The first compose seeds only the terminal box, so a full-width light seed no longer flashes the screen at boot.

## Dirty-rectangle composition

- Each scan-out buffer keeps a coalesced damage rect list.
- A change is added to all three buffers; each buffer applies and clears its own list when composed, so a change reaches the buffer whatever turn it holds in the triple-buffer rotation.
- The presenter packs up to five rects into the present message, 16 bits per coordinate.
- The console flush carries no rect, so it marks the whole sprite.
- A present copies, blends and flushes only the damaged rects instead of the whole ~4 MB sprite.
- One `clflush` per compose replaces the two per-branch flushes.

## Dock icons

- Dock icons come from the Ubuntu Yaru theme, 256 px render.
- Licence: CC BY-SA, © 2018 Sam Hewitt. `CREDITS` and the upstream `YARU-COPYRIGHT` ship beside the icons.
- Each icon is area-averaged from 256 px to the 64 px Dock size, so the glyph edges stay smooth across the downscale.

## Menu bar and window title

- The menu bar and window title bar paint opaque, so the text stays sharp.
- A translucent bar let the moving rain soften the glyph edges.
- The window title text moves up 2 px.

## Exec error

- A missing `/data` mass-storage device now returns `ENODEV`, not `EINVAL`.
- The block server reports "device gone or I/O error".
- The ELF loader reports "cannot read image (I/O error)" instead of "File header error" when the image cannot be loaded.

## Files Changed

| File | Change |
|------|--------|
| `userspace/servers/gpu.c` | Full-width Gen9 sprite; 256-byte aligned scan-out stride; per-buffer damage compose |
| `userspace/servers/console.c` | Centred four-fifths terminal; desktop status bar removed |
| `userspace/compositor/compositor.c` | Damage packing; Yaru icon area filter; opaque menu bar; title text up 2 px |
| `userspace/compositor/icons/*` | Yaru PNGs, `CREDITS`, `YARU-COPYRIGHT` |
| `3rdparty/ports/packages/compositor.sh`, `GNUmakefile` | Ship icons and licences |
| `kernel/proc/syscall/usb.c` | `ENODEV` for a missing device |
| `kernel/proc/elf.c` | I/O error message on load failure |
| `userspace/servers/block.c` | Device-gone read message |

## Testing

- Skylake: full-width chrome with hardware rain and a centred terminal; no boot flash.
- Skylake: `wltest` animates without a full-frame stall; the earlier run completed `A/B exited status=0`.
- The `/data` read failure leaves a clear I/O error line instead of "File header error".
