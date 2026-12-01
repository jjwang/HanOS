# Composite the console background with the compositor windows

## Problem

The console server and the compositor wrote the same framebuffer. The console repainted its terminal and status over the compositor's windows, so a window was covered as soon as the console drew, and the screen flickered. A previous attempt to cover the whole desk with an opaque background hid the terminal behind a grey rectangle.

## Change

- The kernel gives the console a background buffer (`fb_info_t.bg`). `console_srv` allocates it and maps the console's `CONSOLE_FB_VADDR` to it, so the console draws there and never onto the scanout.
- A new `SYS_DISPLAY_COMMIT` composes the scanout: copy `fb->bg` to the real framebuffer, then overlay the last presented window with alpha (transparent pixels skipped). On the GPU path it returns without touching the framebuffer; the GPU server composites there.
- `k_display_present()` on the framebuffer path keeps a reference to the presented buffer and calls the commit. The console calls the commit after `flush()`. Both redraw the window on top, so a console repaint cannot cover it and the background is rebuilt each time (no trail).
- The compositor fills its desktop with transparent pixels and draws opaque windows; the GPU overlay skips transparent pixels (groundwork for the GPU background buffer).
- `scripts/wl-test.sh` takes a `screendump` and checks the pixels: window A (blue) and B (green) are present and the opaque desktop grey does not dominate, which means the terminal background is visible.

## Verification

`scripts/wl-test.sh` reports `wl: PASS` on QEMU. The screendump parse reports `blue=16200 green=21720 grayfrac=0.000`: both windows are overlaid and the opaque desktop grey is absent. No console page fault. The GPU (gen9) path still needs the background double buffer, which is the next stage.
