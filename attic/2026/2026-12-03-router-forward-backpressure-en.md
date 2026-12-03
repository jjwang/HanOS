# Back off when the destination mailbox is full

## Problem

A client occasionally reported `dispatch FAIL` on the Wayland connection. Earlier instrumentation showed the read failing with EIO.

The read path is: client `read` -> `net_recvfrom` -> `router_forward_timeout(SVC_NET, ...)`. When the destination server's mailbox was momentarily full, `ipc_send_objs` failed at once, the forward returned false, `net_recvfrom` returned -1, and the syscall mapped that to EIO. `wl_display_dispatch` treats a read error as fatal.

## Change

`router_forward_timeout` retries the send with a one-millisecond back-off when the destination mailbox is full, bounded by two seconds, before giving up. A blocking forward waits for the server instead of failing on a transient full queue. A non-blocking forward (`timeout_ms == 0`) still gives up at once.

## Verification

After the earlier process-wait and init fixes the failure stopped reproducing: twenty-four runs with the errno instrumentation and the USB device showed no `dispatch FAIL`. Six further runs after this change passed with no `dispatch FAIL`.
