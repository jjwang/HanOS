# 2026-12-06: USB Enumeration and the Black Terminal

## Overview

- The Broadwell test unit showed two intermittent faults: the console terminal came up black, and USB devices (the Kingston U-disk, the FTDI serial adapter) enumerated on some boots.
- Both root causes sat outside the console and USB code, in process dispatch and in the timer the port scan waited on.

## Black terminal

- `sched_pick_cpu()` placed a new user process on any core with an idle task, including the boot core (BSP).
- After the BSP hands the boot thread to the idle loop it reschedules from its own timer interrupt. A process placed there, the console server in this case, never ran.
- The GPU desktop then took the scan-out while the console had not painted its buffer, so the terminal stayed black.
- Fix: `sched_pick_cpu()` skips cpu 0. User work is dispatched to the APs, which schedule normally; the BSP keeps boot, idle and kernel interrupts.

## USB enumeration

- The xHCI port scan waited on `pit_wait()`. That wait follows the PIT tick, and the tick did not advance during enumeration on this unit, so the scan stalled after the first port and later devices (the U-disk, the FTDI serial adapter) did not appear.
- Fix: the scan uses an HPET busy delay (`usb_delay_ms()`), which advances from MMIO regardless of interrupts.
- The SuperSpeed U-disk sits on port 1. `port_reset()` forced RxDetect on every port not already in U0. A U1/U2 port is enabled, in a low-power sub-state; forcing RxDetect tore the link down and raced its retrain, so the U-disk enumerated on some boots.
- Fix: for a U1/U2 port write the link state back to U0, and keep RxDetect for ports that still need training.

## Keyboard

- With the terminal visible, the keyboard still dropped input on some boots. The kernel enabled scanning early, but the controller reconfiguration in `mouse_init` could reset it.
- Fix: the input server, which owns port 0x60, re-sends `0xF4` and drains the ACK before its poll loop.
- Keyboard scancodes are read by polling port 0x60, the same path the touchpad uses.

## Files Changed

| File | Change |
|------|--------|
| `kernel/proc/sched.c` | `sched_pick_cpu()` skips cpu 0 |
| `kernel/device/usb/xhci.c` | `usb_delay_ms()` replaces `pit_wait()`; `port_reset()` wakes a U1/U2 link to U0 instead of forcing RxDetect |
| `kernel/arch/x64/pit.c` | `kbd_enable()` in the kernel; the PIT ISR drops the keyboard drain; `pit_wait()` takes an HPET deadline |
| `userspace/servers/input.c` | `ps2_drain()` polls keyboard and aux; `keyboard_enable()` re-asserts scanning |

## Testing

- Consecutive boots on the Broadwell test unit reach the login prompt with a live terminal and accept keyboard input.
- The U-disk reports `block: GET_INFO ... count 30277632` on consecutive boots; the FTDI serial adapter mirrors the kernel log.
- The kernel brings up four processors (APIC ids 0-3). The MADT lists eight LAPIC records; the extra records are not used.
