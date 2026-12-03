# Load the compositor after its libraries resolve

## Problem

Stressing the Wayland pointer test with `-smp 8` on a single-core host (eight vCPUs on one core) made the compositor fail to start on five of six runs:

```
Error relocating /bin/compositor: wl_shm_buffer_get_data: symbol not found
...
```

The loader resolved the compositor binary but not `libwayland-server`, `libffi` or `libc` from the initrd, so relocation of the libwayland symbols failed. Init then started login, but no client could connect to the compositor and the test checks failed. The same run occasionally lost the QEMU monitor connection.

## Change

- On a ports image, init waits until the VFS exposes `/bin/compositor`, `/lib/libwayland-server.so.0`, `/lib/libffi.so.8` and `/lib/libc.so` before forking the compositor. A plain image has no ports marker and no compositor, so it skips the wait and does not slow down.
- The serial test retries the QEMU monitor connection for up to sixty seconds and treats a failed monitor send as non-fatal, so a dropped monitor no longer aborts the pointer drive.

Also record the open item to validate the Wayland client `dispatch FAIL` on real multi-core hardware in `design/microkernel-todo-*`.

## Verification

- `-smp 4`: three runs passed, no symbol errors.
- `-smp 8` (eight vCPUs on one core): four runs passed with no symbol errors and no `dispatch FAIL`. Before the change the same setup failed five of six runs on the compositor symbol error.
