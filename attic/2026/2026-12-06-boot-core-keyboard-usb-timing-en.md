# 2026-12-06: Boot-Core Dispatch, PS/2 Keyboard Poll and USB Timing

## Overview

- The console process could be dispatched to the boot core (BSP) and then never ran. On the Broadwell test unit the GPU desktop came up with a black terminal.
- The PIT IRQ0 handler drained the PS/2 keyboard in an unbounded loop. When the 8042 kept reporting a byte, the handler did not return and sent no EOI, the PIT stopped ticking, and every `pit_wait()` hung. The same fault reset the machine on some boots.
- The USB port scan waited on `pit_wait()`, so the stalled tick also stopped enumeration. The camera and the FTDI serial adapter did not appear, and the desktop showed no storage.

## Design

### 1. Keep user processes off the boot core

- `sched_pick_cpu()` skips cpu id 0 while `idle_process[0]` is set.
- The BSP keeps boot, idle and kernel interrupts.
- The APs run user work.

### 2. One owner for PS/2 port 0x60

- The PIT ISR no longer reads port 0x60. It advances the tick and wakes the USB HID drain thread.
- `pit_init()` enables keyboard scanning from the kernel (`0xAE`, `0xF4`) before the input server starts. A single owner drains the `0xFA` acknowledge.
- `ps2_drain()` in the input server polls port 0x60. Aux bytes go to the mouse decoder and keyboard bytes to the scancode decoder. The touchpad already used this path.

### 3. `pit_wait()` falls back to the HPET

- `pit_wait()` watches the PIT tick and takes the HPET main counter as a deadline. A lost PIT interrupt cannot hang it.
- The display init still calls `pit_wait()`.

### 4. USB bring-up uses the HPET

- The port scan calls `usb_delay_ms()`, an HPET busy delay, instead of `pit_wait()`.
- `port_reset()` does not force RxDetect on a SuperSpeed port already in U0. Forcing it tore down a trained link and made the retrain race.

## Remaining

- SuperSpeed (USB3) mass-storage enumeration stays intermittent on the Broadwell test unit. The camera and the FTDI serial adapter enumerate every boot, which are USB2 devices. The USB3 Kingston U-disk shows only on some boots. This is tracked as a follow-up.

## Files Changed

| File | Change |
|------|--------|
| `kernel/proc/sched.c` | `sched_pick_cpu()` skips the boot core |
| `kernel/arch/x64/pit.c` | `kbd_enable()` moves keyboard bring-up to the kernel; the PIT ISR drops the keyboard drain; `pit_wait()` gains an HPET deadline |
| `userspace/servers/input.c` | `ps2_drain()` polls keyboard and aux; keyboard command helpers removed |
| `kernel/device/usb/xhci.c` | `usb_delay_ms()` replaces `pit_wait()`; `port_reset()` skips RxDetect on a U0 SuperSpeed link |

## Testing

- Booted the Broadwell test unit. It reaches the login prompt in one boot without a reset.
- The terminal shows the boot summary and the login prompt.
- The keyboard echoes at the login prompt.
- The keyboard and terminal come from the run through the serial console, which mirrors the FTDI adapter on the target.
- The USB3 U-disk still enumerates intermittently; USB2 devices enumerate every boot.
