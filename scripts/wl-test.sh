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
SHOT=${6:-/tmp/hanos-wl.ppm}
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
lines = [b"root\n", b"hanos\n", b"hanos\n", b"/bin/wltest 120 100\n", b"/data/bin/wlsub\n", b"/bin/wlpop\n"]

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
        if grep -aq 'wlc: A frame 25' "$LOG" 2>/dev/null \
            && grep -aq 'wlc: B frame 25' "$LOG" 2>/dev/null; then
            break
        fi
        sleep 0.5; i=$((i + 1))
    done
    python3 - "$MON" "$SHOT" <<'PY2'
import socket, sys, time
s = socket.socket(socket.AF_UNIX)
for _ in range(240):
    try:
        s.connect(sys.argv[1]); break
    except OSError:
        time.sleep(0.25)
time.sleep(0.8)
def cmd(line, wait=0.3):
    # The monitor can drop under heavy load; a failed command must not abort
    # the drive, the shell later reports the missing checks.
    try:
        s.sendall((line + "\n").encode())
    except OSError:
        return
    time.sleep(wait)
def good_shot():
    cmd("screendump %s" % sys.argv[2], 0.5)
    try:
        d = open(sys.argv[2], "rb").read()
    except OSError:
        return False
    i = 0
    def tok():
        nonlocal i
        while i < len(d) and d[i:i+1].isspace(): i += 1
        j = i
        while j < len(d) and not d[j:j+1].isspace(): j += 1
        t = d[i:j]; i = j; return t
    try:
        if d[0:2] != b"P6":
            return False
        tok(); W = int(tok()); H = int(tok()); tok(); i += 1
        def px(X, Y):
            k = i + (Y*W+X)*3
            return (d[k], d[k+1], d[k+2])
        def cnt(x0, y0, x1, y1, p):
            n = 0
            for Y in range(y0, min(y1, H)):
                for X in range(x0, min(x1, W)):
                    if p(px(X, Y)): n += 1
            return n
        blue = cnt(74, 64, 226, 176, lambda c: c[2] > c[0]+30 and c[2] > 100)
        green = cnt(264, 64, 436, 196, lambda c: c[1] > c[0]+30 and c[1] > 100)
        return blue > 200 and green > 200
    except Exception:
        return False
# Grab a steady frame before touching the pointer; retry if the dump caught a
# transient (for example mid-compose) frame.
for _ in range(3):
    if good_shot():
        break
    time.sleep(0.6)
# Pointer starts at the desk centre (400,300). A sits at 70,60 (160x120).
cmd("mouse_move -250 -180")
cmd("mouse_button 1")          # press on A -> focus A, start drag
cmd("mouse_move 120 80", 0.4)  # drag A to 190,140
cmd("mouse_button 0")          # release
cmd("mouse_move 80 -70")       # to B (260,60 180x140) centre
cmd("mouse_button 1")          # press on B -> focus B
cmd("mouse_button 0")
cmd("sendkey z")               # key goes to the focused client (B)
time.sleep(1.5)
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
    grep -aq 'wlpop: done' "$LOG" 2>/dev/null && break
    grep -aq 'wlsub: no wl_subcompositor\|wlsub: globals FAIL\|wlsub: buffer FAIL' "$LOG" 2>/dev/null && break
    grep -aq 'wlpop: no xdg_wm_base\|wlpop: globals FAIL\|wlpop: buffer FAIL\|wlpop: .* configure FAIL' "$LOG" 2>/dev/null && break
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
# The two clients share the serial console, so their own lines can be split by
# concurrent output. The compositor and wltest are single writers: their
# click-focus line proves the focus assignment, and their exit lines prove a
# clean client exit.
check 'compositor: click focus 160x120' 'A keyboard focus'
check 'compositor: drag end'            'drag completion'
check 'compositor: click focus 180x140' 'B keyboard focus'
check 'wlc: B key code='                'key routed to focused client'
check 'wltest: A exited status=0'       'client A exit'
check 'wltest: B exited status=0'       'client B exit'
check 'wltest: launcher done' 'launcher completion'
check 'wlsub: ready' 'subsurface created'
check 'wlsub: done' 'subsurface test completed'
check 'wlpop: toplevel ready' 'popup parent toplevel'
check 'wlpop: popup configure' 'popup configure handshake'
check 'compositor: popup' 'popup placed by positioner'
check 'wlpop: popup configured' 'popup buffer applied'
check 'wlpop: decoration mode' 'server-side decoration negotiation'
check 'wlpop: viewport set' 'viewporter used by client'
check 'compositor: viewport dest 120x80' 'viewporter destination applied'
check 'wlpop: done' 'popup test completed'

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

if python3 - "$SHOT" <<'PY3'
import sys
try:
    d = open(sys.argv[1], "rb").read()
except OSError:
    raise SystemExit("no screendump")
i = 0
def tok():
    global i
    while i < len(d) and d[i:i+1].isspace(): i += 1
    j = i
    while j < len(d) and not d[j:j+1].isspace(): j += 1
    t = d[i:j]; i = j; return t
if d[0:2] != b"P6":
    raise SystemExit("not P6")
tok(); W = int(tok()); H = int(tok()); tok(); i += 1
def px(X, Y):
    k = i + (Y*W+X)*3
    return (d[k], d[k+1], d[k+2])
def cnt(x0, y0, x1, y1, p):
    n = 0
    for Y in range(y0, min(y1,H)):
        for X in range(x0, min(x1,W)):
            if p(px(X,Y)): n += 1
    return n
blue = cnt(74, 64, 226, 176, lambda c: c[2] > c[0]+30 and c[2] > 100)
green = cnt(264, 64, 436, 196, lambda c: c[1] > c[0]+30 and c[1] > 100)
gray = cnt(0, 0, W, H, lambda c: (abs(c[0]-32)+abs(c[1]-40)+abs(c[2]-48) < 24))
frac = gray/float(W*H)
ok = blue > 200 and green > 200 and frac < 0.10
print("visual: %dx%d blue=%d green=%d grayfrac=%.3f %s" % (W,H,blue,green,frac,"ok" if ok else "FAIL"))
raise SystemExit(0 if ok else 1)
PY3
then :
else echo "wl: visual check failed" >&2; status=1; fi

if [ "$status" -ne 0 ]; then
    tail -50 "$LOG" >&2
    exit 1
fi

echo "wl: PASS"
exit 0
