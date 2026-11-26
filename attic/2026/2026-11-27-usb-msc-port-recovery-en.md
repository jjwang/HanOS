# Re-enumerate only the mass-storage port on failure

## Problem

The USB mass-storage stick stalls a bulk transfer after a few idle seconds. Endpoint-level recovery could not revive it, and a whole-controller reset would disturb every USB device.

## Fix

Replace the endpoint recovery with a per-port reset of the mass-storage device only:

- Disable the stale slot.
- Reset the root port the stick sits on.
- Enable a fresh slot, address the device at the reported speed, set its configuration.
- Rebuild the bulk rings and re-run READ CAPACITY.

Other devices keep their slots and endpoints. The retried command then runs on a fresh pipe. A replugged stick recovers on the next `/data` access because that access fails and triggers the same per-port re-enumeration.

## Verification

- QEMU: `boot test PASS`, no panic.
- Skylake USB boot: pending a test with the rebuilt image.

## Files

- `kernel/device/usb/xhci.c`
