# Avoid a false ECHILD when the process server is busy

## Problem

With the USB device attached the test often logged `/bin/login` twice. Init forked a second login while the first shell was still running.

Tracing the wait path showed `wait(-1)` returning ECHILD for a parent that still had a live child. The process server was reachable, but `process_wait` used the default one-second `router_forward` timeout. While the server handled the burst of fork and fd requests from the newly started Wayland clients, the wait request occasionally timed out, and `process_wait` returned -1. `k_waitpid` treats any negative reply that is not `PROC_WAIT_BLOCK` as ECHILD, so init read it as "the shell exited" and forked a second login. A shell that hit the same timeout returned from its own wait early.

The load from the USB stack changed timing enough to make the race frequent.

## Change

`process_wait` now builds the request and calls `router_forward_timeout` with a 30 s budget. A wait is a blocking query, so it must tolerate a process server that is briefly busy instead of reporting a transport timeout as ECHILD. The default timeout stays for the other process calls.

## Verification

With `-device qemu-xhci -device usb-mouse`, eight runs showed zero `/bin/login` second executions and zero ECHILD replies from the wait path. Previously about three of eight runs logged a second login. The pointer still reached the compositor in all eight runs.
