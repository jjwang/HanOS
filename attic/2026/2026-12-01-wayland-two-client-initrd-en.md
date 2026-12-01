# Run the two-client Wayland demo from the initrd

## Problem

On the Skylake laptop the compositor drew one window and the rain desktop froze. The GPU window path composes a single `window_sprite` of at most 512 px, and the compositor presented each window separately. The second present in a frame logged `gpu: present map failed` and the GPU server page-faulted on `0x90001000`, so the server was killed and the second `wltest` run had no GPU path at all. Reusing the fixed present address by unmapping and remapping it each frame also faulted: the remap mapped only the first page.

The Wayland binaries and the data partition lived on the USB disk. A slow or dropped data partition stopped the compositor from starting (`connect FAIL`), and login blocked reading the shadow from `/data`.

## Change

- The compositor composites every window into one desktop buffer and presents it once per frame at (0,0). The per-window present path is gone.
- The GPU server maps a presented buffer once and reuses the mapping. The kernel compares the presented memobj against the last one and sends `GPU_PRESENT_REUSE` (no object, no remap) for the same buffer; only a new buffer remaps. `WINDOW_MAX` covers the desktop, and `GPU_INFO` reports the desktop sprite size so the compositor's desk and pointer origin match the hardware cursor centre.
- The Wayland stack (`compositor`, `wlclient`, `wltest`, `bash`) ships in the initrd and runs from `/bin`. The AF_UNIX socket is `/tmp/wl0`; bind and connect match on the path name in the net server, so no `/data` is touched. `init` starts `/bin/compositor` from the initrd and waits on a pipe until the compositor writes a ready byte, then starts login. When the `/data` shadow cannot be opened, login continues to a shell instead of blocking.
- `scripts/wl-test.sh` starts two independent `wl_shm` clients and injects pointer focus and drag. It checks two surfaces, click focus A then B, the drag, the key routed to the focused client, one client exiting while the other finishes, and that the launcher completes.

## Verification

On the Skylake laptop repeated `wltest` runs show two windows with no `gpu: present map failed` and no GPU page fault, and the rain desktop resumes after the clients exit. `scripts/wl-test.sh` reports `wl: PASS` on QEMU. The key-loss fix at login is recorded separately in `2026-12-01-ps2-keyboard-tick-drain`.
