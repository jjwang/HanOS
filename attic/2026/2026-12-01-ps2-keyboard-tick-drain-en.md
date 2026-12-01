# Drain the PS/2 keyboard from the PIT tick

## Problem

Typing `root` at the login prompt lost the first key on the Skylake laptop, and sometimes lost a whole attempt. Kernel probes showed the IRQ1 handler read the `r` break code but never the `r` make code, so login received `oot`.

The 8042 holds one output byte. The kernel read that byte only on IRQ1. When the IRQ1 edge for the first make was missed (an edge is lost while interrupts are off during startup), the next byte, the break code, overwrote the make in the one-byte buffer and the make was gone. Two more readers also touched the data port (a PIT safety drain, and the userspace input server), so bytes could be consumed or notifications dropped by whichever reader ran.

## Fix

- The PIT (IRQ0, 1000 Hz) drains the keyboard in kernel context once per tick: it reads `0x64` and, while a keyboard byte is pending (status bit 0 set, aux bit 5 clear), reads `0x60` and hands the byte to the input server as an IRQ1 notification.
- The IRQ1 handler only acknowledges the interrupt; it does not read the data port.
- The userspace `ps2_drain()` reads mouse (aux) bytes only and leaves keyboard bytes for the PIT tick.

One reader, a bounded 1 ms service latency, and no dependence on the IRQ1 edge. A byte that arrives is read before the following byte can overwrite it.

## Verification

On the Skylake laptop a single `root` pressed at the login prompt is captured on the first press (the formerly lost `0x13` make now appears) and login accepts `root`. `scripts/wl-test.sh` reports `wl: PASS` on QEMU.
