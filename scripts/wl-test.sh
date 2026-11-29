#!/bin/sh
# Boot release/hdd.img, log in, run /data/bin/wltest, and drive the pointer.
# The launcher starts two independent wl_shm clients (A and B). The checks
# cover two surfaces, per-frame updates, click-to-focus, window drag, and the
# cleanup when one client exits while the other keeps running.
set -u

IMG=${1:-release/hdd.img}
LOG=${2:-/tmp/hanos-wl.log}
MON=${3:-/tmp/hanos-wl.mon}
QMP=${4:-/tmp/hanos-wl.qmp}
SER=${5:-/tmp/hanos-wl.ser}
WAIT_BOOT=${WAIT_BOOT:-150}
WAIT_TEST=${WAIT_TEST:-600}

if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL=-enable-kvm
    CPU=host
    SMP=4
else
    ACCEL=
    CPU=qemu64
    SMP=2
fi

rm -f "$LOG" "$MON" "$QMP" "$SER"
WORK=$(mktemp)
cp "$IMG" "$WORK"

qemu-system-x86_64 $ACCEL -cpu "$CPU" -M q35,smm=off -m 2G -smp "$SMP" \
    -no-reboot -rtc base=localtime \
    -drive id=handisk,if=none,format=raw,file="$WORK" \
    -device ide-hd,drive=handisk,bus=ide.0 \
    -display none -serial "unix:$SER,server=on,wait=off" \
    -monitor "unix:$MON,server,nowait" >/dev/null 2>&1 &
pid=$!

# Bridge the guest serial console and feed the login, then start wltest.
python3 - "$SER" "$LOG" <<'PY' &
import socket
import sys
import time

sock_path, log_path = sys.argv[1], sys.argv[2]
s = socket.socket(socket.AF_UNIX)
for _ in range(120):
    try:
        s.connect(sock_path)
        break
    except OSError:
        time.sleep(0.25)
else:
    raise SystemExit("wl: cannot connect to the serial socket")

log = open(log_path, "ab", buffering=0)
seen = False
tail = b""
lines = [b"root\n", b"hanos\n", b"hanos\n", b"/data/bin/wltest 80 50\n"]

while True:
    try:
        data = s.recv(4096)
    except OSError:
        break
    if not data:
        break
    log.write(data)
    if not seen:
        tail = (tail + data)[-128:]
        if b"/bin/login" in tail:
            time.sleep(3.0)
            for line in lines:
                for byte in line:
                    s.sendall(bytes([byte]))
                    time.sleep(0.02)
                time.sleep(1.5)
            seen = True
PY
bridge=$!

# Wait until both clients are up, then click and drag with the PS/2 pointer.
drive_pointer() {
    i=0
    while [ "$i" -lt 240 ]; do
        if grep -aq 'wlc: A ready' "$LOG" 2>/dev/null \
            && grep -aq 'wlc: B ready' "$LOG" 2>/dev/null; then
            break
        fi
        sleep 0.5; i=$((i + 1))
    done
    python3 - "$MON" <<'PY2'
import socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(60):
    try:
        s.connect(sys.argv[1]); break
    except OSError:
        time.sleep(0.25)
def cmd(line, wait=0.35):
    s.sendall((line + "\n").encode()); time.sleep(wait)
# Pointer starts at the desk centre (400,300). A sits at 70,60 (160x120).
cmd("mouse_move -250 -180")
cmd("mouse_button 1")          # press on A -> focus A, start drag
cmd("mouse_move 120 80")       # drag A to 190,140
cmd("mouse_button 0")          # release
cmd("mouse_move 80 -70")       # to B (260,60 180x140) centre
cmd("mouse_button 1")          # press on B -> focus B
cmd("mouse_button 0")
cmd("sendkey z")               # key goes to the focused client (B)
time.sleep(0.5)
s.close()
PY2
}
if [ "${NO_POINTER:-0}" != 1 ]; then drive_pointer & fi

cleanup() {
    kill -TERM "$bridge" 2>/dev/null || true
    kill -TERM "$pid" 2>/dev/null || true
    i=0
    while [ "$i" -lt 50 ] && kill -0 "$pid" 2>/dev/null; do
        sleep 0.1; i=$((i + 1))
    done
    kill -KILL "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    rm -f "$WORK"
}

i=0
while [ "$i" -lt "$WAIT_BOOT" ]; do
    [ -f "$LOG" ] && grep -aqE 'name "(bash|hansh|login)"|HanOS login' "$LOG" && break
    sleep 1; i=$((i + 1))
done

if ! { [ -f "$LOG" ] && grep -aqE 'name "(bash|hansh|login)"|HanOS login' "$LOG"; }; then
    echo "wl: shell did not start" >&2
    cleanup
    tail -30 "$LOG" 2>/dev/null >&2
    exit 1
fi

i=0
while [ "$i" -lt "$WAIT_TEST" ]; do
    grep -aq 'wltest: launcher done' "$LOG" 2>/dev/null && break
    sleep 1; i=$((i + 1))
done

cleanup

status=0
check() {
    if ! grep -aq "$1" "$LOG"; then
        echo "wl: missing $2" >&2
        status=1
    fi
}

check 'wlc: A ready'        'client A surface'
check 'wlc: B ready'        'client B surface'
check 'wlc: A frame 0'      'client A first frame'
check 'wlc: B frame 0'      'client B first frame'
check 'compositor: ready'   'compositor ready'
check 'compositor: click focus' 'click focus'
check 'wlc: A keyboard enter'   'A keyboard focus'
check 'compositor: drag end'    'drag completion'
check 'wlc: B keyboard enter'   'B keyboard focus'
check 'wlc: B key code='        'key routed to focused client'
check 'wlc: A done'         'client A exit'
check 'wlc: B done'         'client B exit'
check 'wltest: launcher done' 'launcher completion'

if grep -aq 'wlc: .* FAIL\|wltest: .* FAIL\|compositor: .*FAIL' "$LOG"; then
    echo "wl: guest reported failure" >&2
    status=1
fi
errors=$(grep -aEi 'panic|exception|corrupt|File header|PermissionError|Out of memory|page fault|Segmentation' "$LOG" | grep -v 'start_pipeline: pgrp pipe')
if [ -n "$errors" ]; then
    echo "wl: kernel or loader error" >&2
    printf '%s\n' "$errors" >&2
    status=1
fi

if [ "$status" -ne 0 ]; then
    tail -50 "$LOG" >&2
    exit 1
fi

echo "wl: PASS"
exit 0
