# Double-buffer the console background under the GPU windows

## Problem

On the GPU path the console wrote the console sprite directly. The compositor windows were overlaid into the same sprite, and the GPU re-stamped them after the console wrote. A console repaint therefore covered the windows until the next overlay, and the rain and terminal updates kept re-triggering it. Moving a window or typing over one produced a visible flash and trails.

## Change

- The GPU server gives the console a separate background buffer (`console_bg`) and returns it from `GPU_CONSOLE_SURFACE`. The console draws there, never into the scanned-out sprite.
- The GPU rebuilds the scan-out sprite from stable sources: copy `console_bg`, then overlay the window layer's opaque pixels. `gpu_compose_desktop()` does the rebuild, and both sources stay intact.
- A new `GPU_CONSOLE_FLUSH` message tells the server the console redrew its background. The console sends it at the end of `flush()`; the framebuffer path keeps calling `sys_display_commit()`.
- The main loop composes only when a source changed (`desktop_dirty`), set by a console flush or a window present, instead of re-stamping every tick.
- The window layer keeps the compositor's full transparent desk; transparent pixels leave the console background visible, so the terminal and rain show through and the windows stay on top.

## Verification

The QEMU framebuffer path still reports `wl: PASS` (`blue=16200 green=21720 grayfrac=0.000`), so the console background change does not regress it. The GPU path needs a gen9 machine; QEMU has no matching display device. Expected on hardware: the console repaints land in the background buffer, the GPU recomposes the scan-out, windows stay over the terminal and rain, and no repaint covers them.
