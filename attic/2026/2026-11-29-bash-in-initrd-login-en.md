# Ship bash in the initrd and prefer it at login

## Problem

login started `/bin/hansh`. bash loaded from `/data/bin/bash` on the USB disk. A slow or failed read of that file left bash unloaded, and the terminal stayed blank. The USB mass-storage path can time out on its first accesses.

## Change

- Pack the ports bash into the initrd image as `/bin/bash`. The initrd is a tar module loaded into RAM at boot, so bash loads from RAM, not the USB disk.
- `pick_shell()` order: `/bin/bash`, then the login shell from the passwd entry, then `/data/bin/bash`, then `/bin/hansh`.

The initrd copy is taken from the ports stage in the `PORTS_HDD_INITRD` target. The kernel passes the initrd module; the login binary execs `/bin/bash` from RAM.

## Verification

- login starts `/bin/bash` from the initrd; the prompt draws and commands run.
- `scripts/ci-boot-test.sh` reports `boot test PASS`, and the selftest, misc, signalfd, and mm checks pass.
- The readline per-key echo fix (`2026-11-29-select-except-fd-ready`) is verified on this bash.
