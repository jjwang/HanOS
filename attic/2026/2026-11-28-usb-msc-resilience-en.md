# Recover the USB mass-storage pipe like usb-storage

## Problem

A USB3 stick drops a bulk data transfer after a few idle seconds. The operation that hits the drop fails once even though the pipe recovers right after. Login could not save the password, and the first `python` lookup failed.

## Cause

- The transfer stalls at the DATA stage: the CBW (OUT) goes out, the CSW stays stale, and the DATA IN transfer never completes.
- Endpoint recovery reset the endpoint but did not re-point the rings, and a timeout escalated straight to a port power-cycle. The discovering request had already failed.
- Concurrent block requests shared one BOT pipe without serialisation.
- The Bulk-Only reset used interface 0 instead of the mass-storage interface number, and the CSW tag was not verified.

## Fix

- Serialise MSC commands with a sleeping mutex shared by the block path.
- Lightweight recovery first: Bulk-Only reset on the real interface, ClearFeature(HALT) on both bulk endpoints, Reset Endpoint, and Configure Endpoint with reset rings, then retry the same command.
- Fall back to a power-cycled, per-port re-enumeration only when the light path keeps failing.
- Verify the CSW tag against the CBW tag and treat a mismatch as a desync.
- Retry `pw_shadow_get` and `pw_shadow_set` with a short backoff, and refuse to overwrite an unreadable shadow.

## Verification

- Skylake USB boot: `login: password set`, first `g++` compiles, `./a.out` runs, first `python` starts after a short `msc endpoint recovered`.
- QEMU: `boot test PASS`, no panic.

## Files

- `kernel/device/usb/xhci.c`
- `userspace/runtime/passwd.c`
