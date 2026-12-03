# Double-buffer the GPU scan-out and align the cursor to the desktop

## Problem

On the GPU path the two test windows flickered, part of a window did not fill with the client colour, the hardware cursor could sit away from the compositor's pointer so clicks and drags missed the window, and after the clients exited the windows could remain on screen.

- `gpu_compose_desktop` wrote the plane 2 scan-out buffer while the display scanned it, so a frame could be torn and an empty scene might not replace the old windows.
- The hardware cursor moved in screen coordinates and clamped to the screen, while the compositor tracked its pointer in desktop coordinates and clamped to the desktop. Near the desktop edges the two diverged, so the click did not land where the cursor was.
- The client painted a four-pixel border in the edge colour plus the moving band, so the interior was not the plain fill colour.

## Change

- Double-buffer plane 2. Compose into the back buffer, flush it, then point the plane at it. The display never scans a buffer being written, and an empty scene (after the clients exit) fully replaces the old windows.
- Track the hardware cursor in desktop coordinates and clamp it to the desktop, then set it to `desktop_pos + desk`. It matches the compositor's pointer and hit test, so clicks and drags land on the window under the cursor.
- The client paints a solid fill colour with only the moving band; the border is gone.

## Verification

The QEMU framebuffer path passes three of three runs with `visual: ... blue=16200 green=21720 grayfrac=0.000 ok`. The GPU changes need a gen9 machine; QEMU has no matching display device.
