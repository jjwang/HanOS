# Always start login on a ports image

## Problem

On a ports image, init waited for `/bin/bash` or `/data/bin/bash`. When bash was late (the data partition not mounted yet, or the lookup delayed), init fell back to a bare `/bin/hansh`. That skipped authentication and, more visibly, hid the `/bin/login` prompt. The test harness waits for `/bin/login` and feeds the credentials and the test command only when it sees it, so the run never started the Wayland clients.

## Change

On a ports image init starts `/bin/login` after the bash wait instead of falling back to a bare shell. Login picks the shell itself and already falls back to `/bin/hansh` when bash is missing, so authentication stays and the login prompt always appears. The plain-image path still starts `/bin/hansh` directly.

## Verification

Six runs with `-device qemu-xhci -device usb-mouse` executed `/bin/login` exactly once per boot and never `/bin/hansh`. All six printed `wl: PASS`. Before the change one run in several fell back to `/bin/hansh` and the harness never fed the test command.
