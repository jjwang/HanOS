#!/bin/sh
# Boot release/hdd.img and stress the Terminal and Minesweeper windows through
# the QEMU monitor: login, launch, shell output, maximize, restore, minimize,
# Dock restore, drag, board clicks and repeated redraw checks.
set -u

IMG=${1:-release/hdd.img}
LOG=${2:-/tmp/hanos-desktop-stress.log}
MON=${3:-/tmp/hanos-desktop-stress.mon}
SER=${4:-/tmp/hanos-desktop-stress.ser}
SHOT=${5:-/tmp/hanos-desktop-stress.ppm}
ITERS=${ITERS:-4}
WAIT_BOOT=${WAIT_BOOT:-180}

if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL=-enable-kvm
    CPU=host
    SMP=4
else
    ACCEL=
    CPU=qemu64
    SMP=2
fi

rm -f "$LOG" "$MON" "$SER" "$SHOT"
WORK=$(mktemp)
cp "$IMG" "$WORK"

qemu-system-x86_64 $ACCEL -cpu "$CPU" -M q35,smm=off -m 2G -smp "$SMP" \
    -no-reboot -rtc base=localtime \
    -drive id=handisk,if=none,format=raw,file="$WORK" \
    -device ide-hd,drive=handisk,bus=ide.0 \
    -display none -serial "unix:$SER,server=on,wait=off" \
    -monitor "unix:$MON,server,nowait" >/dev/null 2>&1 &
pid=$!

python3 - "$SER" "$LOG" <<'PY' &
import socket
import sys
import time

sock_path, log_path = sys.argv[1], sys.argv[2]
s = socket.socket(socket.AF_UNIX)
for _ in range(160):
    try:
        s.connect(sock_path)
        break
    except OSError:
        time.sleep(0.25)
else:
    raise SystemExit("stress: cannot connect to the serial socket")

log = open(log_path, "ab", buffering=0)
while True:
    try:
        data = s.recv(4096)
    except OSError:
        break
    if not data:
        break
    log.write(data)
PY
bridge=$!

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
trap cleanup EXIT INT TERM

i=0
while [ "$i" -lt "$WAIT_BOOT" ]; do
    [ -f "$LOG" ] && grep -aq 'compositor: ready' "$LOG" && break
    sleep 1; i=$((i + 1))
done
if ! grep -aq 'compositor: ready' "$LOG" 2>/dev/null; then
    echo "stress: compositor did not start" >&2
    exit 1
fi

status=0
python3 - "$MON" "$LOG" "$SHOT" "$ITERS" <<'PY' || status=$?
import socket
import sys
import time

mon, log_path, shot_path = sys.argv[1], sys.argv[2], sys.argv[3]
iters = int(sys.argv[4])
s = socket.socket(socket.AF_UNIX)
for _ in range(240):
    try:
        s.connect(mon)
        break
    except OSError:
        time.sleep(0.25)
time.sleep(0.5)

cur = [400, 300]

def cmd(line, wait=0.2):
    try:
        s.sendall((line + "\n").encode())
    except OSError:
        return
    time.sleep(wait)

def log_text():
    try:
        return open(log_path, "rb").read().decode("latin1")
    except OSError:
        return ""

def count(pat):
    return log_text().count(pat)

def wait_count(pat, base, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        if count(pat) > base:
            return True
        time.sleep(0.2)
    return False

def sendkey(key, wait=0.35):
    cmd("sendkey " + key, wait)

def type_line(text):
    for ch in text:
        if ch == " ":
            k = "spc"
        elif ch == "/":
            k = "slash"
        elif ch == ".":
            k = "dot"
        elif ch == "-":
            k = "minus"
        else:
            k = ch
        sendkey(k, 0.3)
    sendkey("ret", 0.4)

def goto(x, y):
    dx, dy = x - cur[0], y - cur[1]
    while dx != 0 or dy != 0:
        sx = max(-100, min(100, dx))
        sy = max(-100, min(100, dy))
        cmd("mouse_move %d %d" % (sx, sy), 0.1)
        dx -= sx
        dy -= sy
    time.sleep(0.1)
    cur[0], cur[1] = x, y

def click_at(x, y, button=1):
    goto(x, y)
    cmd("mouse_button %d" % button, 0.15)
    cmd("mouse_button 0", 0.3)

def drag(from_xy, to_xy):
    goto(*from_xy)
    cmd("mouse_button 1", 0.15)
    dx, dy = to_xy[0] - from_xy[0], to_xy[1] - from_xy[1]
    while dx != 0 or dy != 0:
        sx = max(-80, min(80, dx))
        sy = max(-80, min(80, dy))
        cmd("mouse_move %d %d" % (sx, sy), 0.15)
        dx -= sx
        dy -= sy
    cur[0], cur[1] = to_xy
    cmd("mouse_button 0", 0.35)

def screenshot(tag):
    cmd("screendump " + shot_path, 0.5)
    try:
        d = open(shot_path, "rb").read()
    except OSError:
        return None
    i = 0
    def tok():
        nonlocal i
        while i < len(d) and d[i:i+1].isspace():
            i += 1
        j = i
        while j < len(d) and not d[j:j+1].isspace():
            j += 1
        t = d[i:j]; i = j
        return t
    try:
        if d[0:2] != b"P6":
            return None
        tok()
        w = int(tok())
        h = int(tok())
        tok()
        i += 1
        return (d, i, w, h)
    except Exception:
        return None

def shot_pixel(im, x, y):
    d, off, w, h = im
    if x < 0 or y < 0 or x >= w or y >= h:
        return (0, 0, 0)
    k = off + (y * w + x) * 3
    return (d[k], d[k + 1], d[k + 2])

def shot_count(im, rect, colors, tol=5):
    if im is None:
        return -1
    d, off, w, h = im
    x0, y0, x1, y1 = rect
    n = 0
    cs = [(r, g, b) for (r, g, b) in colors]
    for y in range(y0, min(y1, h), 2):
        row = off + y * w * 3
        for x in range(x0, min(x1, w), 2):
            k = row + x * 3
            r, g, b = d[k], d[k + 1], d[k + 2]
            for cr, cg, cb in cs:
                if abs(r - cr) <= tol and abs(g - cg) <= tol and abs(b - cb) <= tol:
                    n += 1
                    break
    return n

def poll_shot(pred, tag, timeout=25):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        im = screenshot(tag)
        if im is not None:
            last = im
            if pred(im):
                return im
        time.sleep(0.35)
    return last

def frame_diff(a, b, rect):
    if a is None or b is None:
        return -1
    da, oa, wa, ha = a
    db, ob, wb, hb = b
    if wa != wb or ha != hb:
        return -1
    x0, y0, x1, y1 = rect
    n = 0
    for y in range(y0, min(y1, ha)):
        ra = oa + y * wa * 3
        rb = ob + y * wb * 3
        for x in range(x0, min(x1, wa)):
            ka = ra + x * 3
            kb = rb + x * 3
            if da[ka:ka+3] != db[kb:kb+3]:
                n += 1
    return n

def require_stable(rect, tag, frames=3, timeout=10):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        first = screenshot(tag)
        time.sleep(0.12)
        bad = 0
        if first is None:
            continue
        ok = True
        for _ in range(frames - 1):
            time.sleep(0.12)
            nxt = screenshot(tag)
            d = frame_diff(first, nxt, rect)
            if d < 0:
                ok = False
                break
            bad += d
            last = nxt
        if ok and bad == 0:
            return True
        time.sleep(0.2)
    raise SystemExit("stress: FAIL: flicker in %s (%d diffs)" % (tag, bad if last else -1))

def title_green(im, gx, gy):
    p = shot_pixel(im, gx + 3, gy + 3)
    if not (p[1] > 140 and p[1] > p[0] + 40 and p[1] > p[2] + 30):
        return False
    b = shot_pixel(im, gx + 12, gy)
    return abs(b[0] - 59) <= 10 and abs(b[1] - 59) <= 10 and abs(b[2] - 61) <= 10

def wait_title_green(gx, gy, tag, timeout=25):
    return poll_shot(lambda im: title_green(im, gx, gy), tag, timeout)

def require(cond, msg):
    if not cond:
        raise SystemExit("stress: FAIL: " + msg)

# Graphical login.
for _ in range(4):
    k0 = count("compositor: login confirm")
    ok0 = count("compositor: login ok")
    type_line("hanos")
    if wait_count("compositor: login confirm", k0, 30):
        type_line("hanos")
    if wait_count("compositor: login ok", ok0, 35):
        break
require(count("compositor: login ok") > 0, "login")
time.sleep(1.5)

TERM_BG = [(30, 30, 34)]
MS_CELL = [(124, 133, 148)]
TERM_RECT = (70, 60, 790, 560)

# --- Terminal stress ---
click_at(371, 570)
require(wait_count("terminal: ready", 0, 40), "terminal launch")
require(wait_count("terminal: focused", 0, 30), "terminal focus")
time.sleep(0.5)
im = poll_shot(lambda im: shot_count(im, TERM_RECT, TERM_BG) > 20000,
               "term-normal")
require(shot_count(im, TERM_RECT, TERM_BG) > 20000, "terminal normal frame")
require_stable((80, 70, 360, 170), "term-normal-stable")
type_line("echo termok")
require(wait_count("termok", 0, 20), "terminal echo input")
for _ in range(2):
    m0 = count("passwd")
    type_line("/bin/ls /bin")
    require(wait_count("passwd", m0, 20), "terminal output burst")
require(count("passwd") >= 2, "terminal repeated output")

term_max0 = count("compositor: maximize=1")
term_rest0 = count("compositor: maximize=0")
term_min0 = count("compositor: minimize=1")
term_focus0 = count("terminal: focused")
for i in range(iters):
    click_at(126, 46)  # Terminal green button at 70,60
    require(wait_count("compositor: maximize=1", term_max0 + i, 20),
            "terminal maximize cycle %d" % i)
    wait_title_green(56, 38, "term-max-geom")
    im = poll_shot(lambda im: abs(shot_pixel(im, 10, 300)[0] - 30) <= 5
                   and abs(shot_pixel(im, 10, 300)[1] - 30) <= 5
                   and abs(shot_pixel(im, 10, 300)[2] - 34) <= 5,
                   "term-max")
    p = shot_pixel(im, 10, 300)
    require(abs(p[0] - 30) <= 5 and abs(p[1] - 30) <= 5
            and abs(p[2] - 34) <= 5, "terminal maximized frame")
    require_stable((30, 70, 360, 170), "term-max-stable")
    click_at(56, 38)  # maximized green button
    require(wait_count("compositor: maximize=0", term_rest0 + i, 20),
            "terminal restore cycle %d" % i)
    wait_title_green(126, 46, "term-restore-geom")
    poll_shot(lambda im: shot_count(im, TERM_RECT, TERM_BG) > 20000
              and abs(shot_pixel(im, 10, 300)[0] - 30) > 5, "term-restore-wait")
    click_at(106, 46)  # Terminal yellow button at 70,60
    require(wait_count("compositor: minimize=1", term_min0 + i, 20),
            "terminal minimize cycle %d" % i)
    im = poll_shot(lambda im: shot_count(im, TERM_RECT, TERM_BG) < 30000,
                   "term-min")
    hidden = shot_count(im, TERM_RECT, TERM_BG)
    require(hidden < 30000, "terminal hidden frame cycle %d (%d)" % (i, hidden))
    min_rest0 = count("compositor: minimize=0")
    click_at(106, 46)  # must not hit an invisible minimized title
    time.sleep(0.5)
    require(count("compositor: minimize=0") == min_rest0,
            "minimized title hidden cycle %d" % i)
    click_at(371, 570)
    require(wait_count("compositor: dock 0 focus", i, 20),
            "terminal dock restore cycle %d" % i)
    require(wait_count("terminal: focused", term_focus0 + i, 20),
            "terminal refocus cycle %d" % i)
    wait_title_green(126, 46, "term-dock-geom")
    im = poll_shot(lambda im: shot_count(im, TERM_RECT, TERM_BG) > 20000,
                   "term-restored")
    require(shot_count(im, TERM_RECT, TERM_BG) > 20000,
            "terminal restored frame cycle %d" % i)
    require_stable((80, 70, 360, 170), "term-restored-stable-%d" % i)
    m0 = count("passwd")
    type_line("/bin/ls /bin")
    require(wait_count("passwd", m0, 20), "terminal output after restore %d" % i)

# Drag the Terminal title bar and restore it.
drag0 = count("compositor: drag end")
drag((400, 40), (440, 70))
require(wait_count("compositor: drag end", drag0, 20), "terminal drag")
time.sleep(0.6)
drag((440, 70), (430, 40))
require(wait_count("compositor: drag end", drag0 + 1, 20), "terminal drag back")
time.sleep(0.6)
m0 = count("passwd")
type_line("/bin/ls /bin")
require(wait_count("passwd", m0, 20), "terminal output after drag")
# Resize Terminal by dragging its bottom-right corner down and back.
rs0 = count("compositor: resize")
drag((785, 550), (650, 470))
require(wait_count("compositor: resize", rs0, 20), "terminal resize shrink")
time.sleep(0.8)
require_stable((80, 70, 360, 170), "term-resize-stable")
drag((645, 465), (790, 560))
require(wait_count("compositor: resize", rs0 + 1, 20), "terminal resize grow")
time.sleep(0.8)
require_stable((80, 70, 360, 170), "term-resize-back-stable")
m0 = count("passwd")
type_line("/bin/ls /bin")
require(wait_count("passwd", m0, 20), "terminal output after resize")

# Close Terminal through its red button and wait for the surface to free.
close0 = count("compositor: close")
free0 = count("comp: free")
click_at(86, 46)
require(wait_count("compositor: close", close0, 20), "terminal close")
require(wait_count("comp: free", free0, 20), "terminal surface free")
time.sleep(1.0)

# --- Minesweeper stress ---
click_at(429, 570)
require(wait_count("minesweeper: ready", 0, 40), "minesweeper launch")
time.sleep(0.5)
MS_RECT = (260, 60, 620, 460)
im = poll_shot(lambda im: shot_count(im, MS_RECT, MS_CELL) > 300, "ms-normal")
require(shot_count(im, MS_RECT, MS_CELL) > 300, "minesweeper normal frame")
require_stable((300, 90, 580, 420), "ms-normal-stable")

def ms_new_button(maximized):
    return (757, 75) if maximized else (589, 82)

def ms_board_cell(maximized, r, c):
    if maximized:
        return (208 + 48 * c, 145 + 48 * r)
    return (260 + 13 + 37 * c + 18, 60 + 56 + 37 * r + 18)

ms_max0 = count("compositor: maximize=1")
ms_rest0 = count("compositor: maximize=0")
ms_min0 = count("compositor: minimize=1")
ms_dock0 = count("compositor: dock 1 focus")
ms_drag0 = count("compositor: drag end")
for i in range(iters):
    click_at(316, 46)  # Minesweeper green button at 260,60
    require(wait_count("compositor: maximize=1", ms_max0 + i, 20),
            "minesweeper maximize cycle %d" % i)
    wait_title_green(56, 38, "ms-max-geom")
    im = poll_shot(lambda im: abs(shot_pixel(im, 10, 300)[0] - 29) <= 6
                   and abs(shot_pixel(im, 10, 300)[1] - 32) <= 6
                   and abs(shot_pixel(im, 10, 300)[2] - 38) <= 6,
                   "ms-max")
    p = shot_pixel(im, 10, 300)
    require(abs(p[0] - 29) <= 6 and abs(p[1] - 32) <= 6
            and abs(p[2] - 38) <= 6, "minesweeper maximized frame %d" % i)
    require_stable((200, 130, 620, 540), "ms-max-stable-%d" % i)
    # Board clicks and right-click flags on the maximized grid.
    for k in range(3):
        r = (i * 2 + k * 3) % 9
        c = (i + k * 4) % 9
        click_at(*ms_board_cell(True, r, c))
        time.sleep(0.2)
    x, y = ms_board_cell(True, (i * 3) % 9, (i * 2) % 9)
    click_at(x, y, 4)
    time.sleep(0.2)
    click_at(*ms_new_button(True))
    time.sleep(0.4)
    click_at(56, 38)  # maximized green button
    require(wait_count("compositor: maximize=0", ms_rest0 + i, 20),
            "minesweeper restore cycle %d" % i)
    wait_title_green(316, 46, "ms-restore-geom")
    poll_shot(lambda im: shot_count(im, MS_RECT, MS_CELL) > 300
              and abs(shot_pixel(im, 10, 300)[0] - 29) > 6, "ms-restore-wait")
    # Minimize the restored window.
    click_at(296, 46)  # Minesweeper yellow button at 260,60
    require(wait_count("compositor: minimize=1", ms_min0 + i, 20),
            "minesweeper minimize cycle %d" % i)
    im = poll_shot(lambda im: shot_count(im, MS_RECT, MS_CELL, tol=2) < 50,
                   "ms-min")
    hidden = shot_count(im, MS_RECT, MS_CELL, tol=2)
    require(hidden < 50, "minesweeper hidden frame cycle %d (%d)" % (i, hidden))
    min_rest0 = count("compositor: minimize=0")
    click_at(296, 46)
    time.sleep(0.5)
    require(count("compositor: minimize=0") == min_rest0,
            "minesweeper hidden title cycle %d" % i)
    click_at(429, 570)
    require(wait_count("compositor: dock 1 focus", ms_dock0 + i, 20),
            "minesweeper dock restore cycle %d" % i)
    wait_title_green(316, 46, "ms-dock-geom")
    im = poll_shot(lambda im: shot_count(im, MS_RECT, MS_CELL) > 300,
                   "ms-restored")
    require(shot_count(im, MS_RECT, MS_CELL) > 300,
            "minesweeper restored frame cycle %d" % i)
    require_stable((300, 90, 580, 420), "ms-restored-stable-%d" % i)
    # Drag the title bar and return it to the original slot.
    drag((400, 44), (438, 66))
    require(wait_count("compositor: drag end", ms_drag0 + i * 2, 20),
            "minesweeper drag cycle %d" % i)
    time.sleep(0.4)
    drag((438, 66), (400, 44))
    require(wait_count("compositor: drag end", ms_drag0 + i * 2 + 1, 20),
            "minesweeper drag back cycle %d" % i)
    time.sleep(0.5)

# Resize Minesweeper by dragging its bottom-right corner down and back.
ms_rs0 = count("compositor: resize")
drag((612, 452), (520, 400))
require(wait_count("compositor: resize", ms_rs0, 20), "minesweeper resize shrink")
time.sleep(0.8)
require_stable((300, 90, 500, 370), "ms-resize-stable")
drag((515, 395), (620, 460))
require(wait_count("compositor: resize", ms_rs0 + 1, 20), "minesweeper resize grow")
time.sleep(0.8)
require_stable((300, 90, 580, 420), "ms-resize-back-stable")

# A final concurrent check: launch Terminal over the running Minesweeper.
tr0 = count("terminal: ready")
tf0 = count("terminal: focused")
click_at(371, 570)
require(wait_count("terminal: ready", tr0, 40), "concurrent terminal launch")
require(wait_count("terminal: focused", tf0, 30), "concurrent terminal focus")
time.sleep(1.5)
type_line("echo concurrentok")
require(wait_count("concurrentok", 0, 20), "concurrent terminal input")
time.sleep(0.5)
im = poll_shot(lambda im: shot_count(im, TERM_RECT, TERM_BG) > 20000, "final")
require(im is not None, "final screenshot")
s.close()
PY
rc=$?
if [ "$status" -ne 0 ] || [ "$rc" -ne 0 ]; then
    echo "desktop-stress: FAIL" >&2
    tail -80 "$LOG" 2>/dev/null >&2
    exit 1
fi

if grep -aq 'FAIL\|panic\|exception\|corrupt\|Page Fault\|page fault\|Segmentation' "$LOG"; then
    echo "desktop-stress: guest reported error" >&2
    grep -aEi 'FAIL|panic|exception|corrupt|Page Fault|page fault|Segmentation' "$LOG" | tail -20 >&2
    exit 1
fi
echo "desktop-stress: PASS ($ITERS cycles)"
