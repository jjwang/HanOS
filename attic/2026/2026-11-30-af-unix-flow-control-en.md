# Give AF_UNIX sends flow control and honor MSG_DONTWAIT

## Problem

The net server's `sock_push()` copied only up to `NET_RBUF` bytes and dropped the rest, but `NET_SENDTO` reported the full length. A receiver under load silently lost part of a stream. `k_sendmsg()` ignored `MSG_DONTWAIT`, so a libwayland flush could block. `NET_POLL` reported a connected unix stream writable even when the peer queue was full. Under continuous Wayland updates these paths stalled the compositor or corrupted the protocol stream (`wl_display: error 0: invalid object 0`).

## Change

- `NET_SENDTO` for a unix stream pushes only the bytes the peer ring can take and replies with that count. A full ring replies `-EAGAIN`. Nothing is dropped.
- `NET_POLL` and the poll-wake pass report a unix stream writable only when the peer ring has free space.
- `k_sendmsg()` honors `MSG_DONTWAIT`: a non-blocking send returns `EAGAIN` so libwayland keeps the unsent bytes and retries; a blocking send waits for space and retries.
- `net_sendto()` propagates the net server errno. `k_sendto()` and `k_sendmsg()` map it, so `EAGAIN` and `EPIPE` reach the caller instead of a generic `EIO`.

## Verification

- `scripts/wl-test.sh` reports `wl: PASS` with two clients running continuous `wl_shm` updates and per-frame callbacks.
- The run shows no `invalid object` error and no dropped-message stall.
- `scripts/ci-boot-test.sh` reports `boot test PASS`; the selftest, misc, signalfd and mm checks pass with no panic.
