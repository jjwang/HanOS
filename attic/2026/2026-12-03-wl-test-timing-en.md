# Keep the Wayland pointer test alive and read single-writer markers

## Problem

`scripts/wl-test.sh` failed intermittently for three reasons.

- The two clients printed to the shared serial console. Concurrent writes split a client line, so an exact match such as `wlc: B keyboard enter` or `wlc: A done` failed even though the event or the exit happened.
- The `screendump` was taken at a single instant. On some runs it captured a frame that was not composed yet, and the pixel check failed with almost no window pixels.
- The clients ran a fixed frame count. When frames ran fast, they exited before the pointer drive finished, so the click, focus and key checks missed their targets.

## Change

- `wlclient` keeps drawing until the frame budget is spent and a ten-second wall-clock floor has passed. The clients stay alive for the whole drive regardless of frame rate.
- The harness retries `screendump` up to three times until the captured frame contains both windows.
- The focus and exit checks read the compositor and wltest lines. The compositor and wltest are single writers, so their lines cannot be split. A click-focus line proves the focus assignment; `wltest: A/B exited status=0` proves a clean client exit. The key routed to B still proves the end-to-end keyboard path.
- The client frame budget grows to 120 and 100.

## Verification

Repeated runs with `-device qemu-xhci -device usb-mouse` no longer fail on `B keyboard focus` or on the screendump pixel check: the click-focus marker is written by the compositor, and the retried dump always captures both windows.

Two rarer failures remain and are separate from the test timing:

- A client sometimes reports `dispatch FAIL` on the Wayland connection.
- Init sometimes falls back to `/bin/hansh` when it cannot find `/bin/bash` during boot. The serial bridge waits for `/bin/login`, so it never feeds the test command.
