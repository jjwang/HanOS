# Run two shm clients with pointer window management

## Problem

The compositor handled one surface. It drew the latest committed buffer at a fixed position, focused the last commit, and had no pointer. A single-client test could pass, but it did not show two independent clients, window placement, click focus, or dragging.

## Change

Compositor (`userspace/compositor/compositor.c`):

- Keep a table of surfaces in z-order. Assign a window slot from the create order and place windows in a cascade.
- Copy each committed `wl_shm` buffer into a per-surface memfd, release the client buffer at once, and present each window rectangle in z-order. On a move or destroy, fill the old rectangle from a solid background buffer. Clamp a window to the desk so a drag cannot leave the screen.
- Track the pointer from mouse deltas, starting at the desk centre. On a left press, hit-test the topmost window, raise it, focus it, and start a drag. Drag moves the window by the pointer offset. A release ends the drag.
- Store one keyboard and one pointer resource per client. Focus sends `wl_keyboard.leave` to the old client and `wl_keyboard.enter` to the new one. Keys go only to the focused client.
- Answer a `wl_surface.frame` request at once with `wl_callback.done` and destroy the callback, so a client paces on its own loop.

Pointer path (PS/2 to compositor):

- The input server carries the button mask in `INPUT_MOUSE_TAG` `words[2]` (`include/bootinfo.h` layout, `include/protocol.h` `TTY_MOUSE`).
- The kernel input thread calls `gpu_cursor_move()` and `tty_server_deliver_pointer()`.
- The tty server forwards `TTY_MOUSE` to the key subscriber. The compositor reads it beside `TTY_KEY`.

Clients:

- `userspace/compositor/wlclient.c` is one client. It connects, binds `wl_compositor`, `wl_shm`, `wl_seat`, creates a surface and an `wl_shm` buffer, paints a moving stripe, and runs a frame-callback loop.
- `userspace/compositor/wltest.c` is the launcher. It starts A, waits on a pipe until the compositor has processed A's `create_surface`, then starts B, so A takes the first slot. It waits for both and reports their exit status.

## Verification

`scripts/wl-test.sh` boots the ports image, logs in, runs `/data/bin/wltest 80 50`, and injects PS/2 pointer moves and buttons through the QEMU monitor. The run reports `wl: PASS`:

- Both clients connect and print `wlc: A ready` and `wlc: B ready`.
- `compositor: click focus` fires for A, then for B, and `wlc: A keyboard enter` / `wlc: B keyboard enter` follow.
- `compositor: drag end at 190,140` shows the drag moved A.
- The key after the B click reaches B (`wlc: B key code=55`).
- B prints `wlc: B done frames=50`, A keeps running and prints `wlc: A done frames=80`, then the launcher prints `wltest: launcher done`.

`make` builds the ISO and `scripts/ci-boot-test.sh` reports `boot test PASS`; the selftest, misc, signalfd and mm checks pass with no panic.

On the QEMU firmware framebuffer a present copies the window and the frame rate is low, so the test uses small frame counts. The client frame-callback loop and the disconnect path both run; a larger count only needs a longer wait.
