# Keep select() except fds clear without an exception

## Problem

bash readline showed a typed character only at Enter. A single key typed after an idle prompt did not appear until the next input or the newline. Continuous typing looked normal.

`select_common()` marked every fd in the same set as ready:

```
if (efds != NULL && (in[2][bit] & mask)) {
    out[2][bit] |= mask;
    any = true;
}
```

readline probes for pending input with `_rl_input_available()` and `_rl_input_queued()`. Both call `select(tty + 1, &readfds, NULL, &exceptfds, &timeout)` and put the tty in the read set and the except set. The kernel reported the tty ready through the except set on every call. readline then assumed input was always queued, read the next key before redrawing, and deferred `rl_redisplay()` until the newline. `rl_redisplay()` ends with `fflush(rl_outstream)`, which makes the echo visible, so the whole line flushed only at Enter. This build defines `READLINE_CALLBACKS`, so the callback driver batches the redisplay the same way.

Isolation narrowed the fault:

- A small program that called `select()` on the read set and then `read(1)` returned each key at once. The read and wake path was fine.
- A minimal `readline()` program reproduced the delay.
- With no key pending, `_rl_input_available()` and `_rl_input_queued(0)` both returned 1. The false ready came from the except set.

## Fix

`select_common()` leaves except fds clear. The tty and pipes raise no exceptional condition (out-of-band data or error), so a watched except fd stays clear. Removing the unconditional `out[2][bit] |= mask` and the matching `any = true` stops the false ready. Readiness on the read set and the write set is unchanged.

## Verification

- With no key pending, `_rl_input_available()` returns 0.
- bash echoes a key at the key press. The fd2 write for `x` lands 2.495 s before the Enter newline.
- The minimal `readline()` program echoes each key as it arrives.
- `scripts/ci-boot-test.sh` reports `boot test PASS`. The selftest, misc, signalfd, and mm checks pass. No panic, exception, or corrupt line appears in the serial log.
