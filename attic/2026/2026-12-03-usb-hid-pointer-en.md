# Keep the endpoint slot context and drive HID polling from the PIT

## Problem

The USB HID pointer was unreliable. On the framebuffer path the pointer events sometimes never reached the compositor.

Two causes:

- `configure_endpoint`, `msc_configure` and `ch340_configure_ep` called `input_clear()` and then set only the Context Entries field. The Configure Endpoint command copies the input Slot Context into the live device context, so Speed, root hub port, route string and address were zeroed. Speed 0 is invalid.
- The HID drain thread polled with a timed `sched_sleep`. Under load its wakeup was unreliable: the thread was observed not running for tens of seconds while a completed transfer waited in the event ring. QEMU tracing confirmed the controller had queued the completion event.

## Change

- Preserve the live Slot Context when configuring an endpoint: copy `dcbaa[slot]` into the input Slot Context and update only Context Entries (bits 31:27). Apply this in all three configure paths.
- Derive the HID DCI from the endpoint address (`2 * number + direction`) instead of assuming 3; use interval 1 and leave the interrupter disabled while polling.
- Do not spawn a separate `usbhid` thread; let `usb_init_thread` continue as the drain loop. Wake it through `sched_wake_key` from the PIT tick (250 Hz), the same reliable path the PS/2 keyboard and the IPC servers use, instead of a timed `sched_sleep`.
- Rebuild the ports `compositor` package when `compositor.c`, `wlclient.c`, `wltest.c` or `sysfunc.c` change. The build previously checked only the package script, so source edits were not compiled.

## Verification

`scripts/wl-test.sh` with `-device qemu-xhci -device usb-mouse` delivered the pointer in 16 of 16 runs, with no lost pointer-event runs and no client stall or `dispatch FAIL`. Firmware and kernel enumerate normally.

The remaining occasional test failures come from the Wayland clients failing to start (login respawn) and a missing `B keyboard focus` marker. Both reproduce without the USB device and do not involve the pointer.

A second, separate defect remains in QEMU: the xHCI interrupt endpoint is occasionally not serviced at all, so no completion is queued. The guest driver cannot fix that from the event ring.
