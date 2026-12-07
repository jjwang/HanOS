#!/bin/sh
# Capture the guest serial console on a USB-serial port.
#
#   ./serial-listen.sh [logfile]   start a fresh capture into logfile
#   ./serial-listen.sh stop        stop the capture
#
# Defaults: device /dev/ttyUSB0 (override with SERIAL_DEV), log
# /tmp/hanos-serial.log. The reader runs detached (setsid), so closing the
# terminal does not stop it; the log keeps growing across reboots.
set -u

# Prefer a CH340 (1a86) adapter when present, otherwise ttyUSB0.
pick_dev() {
    if [ -n "${SERIAL_DEV:-}" ]; then echo "$SERIAL_DEV"; return; fi
    for t in /dev/ttyUSB*; do
        [ -e "$t" ] || continue
        v=$(cat "/sys/class/tty/$(basename "$t")/device/../../idVendor" 2>/dev/null)
        if [ "$v" = "1a86" ]; then echo "$t"; return; fi
    done
    echo /dev/ttyUSB0
}
DEV=$(pick_dev)
PIDFILE=/tmp/hanos-serial.pid
LOG=${1:-/tmp/hanos-serial.log}

stop_capture() {
    if [ -f "$PIDFILE" ]; then
        kill "$(cat "$PIDFILE")" 2>/dev/null
        rm -f "$PIDFILE"
    fi
    # Kill any leftover reader on this device (match a process named cat whose
    # command line names the port); leave other cat processes alone.
    for p in $(pgrep -x cat 2>/dev/null); do
        if grep -qa "$(basename "$DEV")" "/proc/$p/cmdline" 2>/dev/null; then
            kill "$p" 2>/dev/null
        fi
    done
}

if [ "${1:-}" = "stop" ]; then
    stop_capture
    echo "serial-listen: stopped"
    exit 0
fi

stop_capture
sleep 1

# 115200 8N1 raw. clocal avoids stty/cat blocking on the modem-control lines.
if ! stty -F "$DEV" 115200 cs8 -cstopb -parenb clocal -crtscts -ixon -ixoff raw -echo; then
    echo "serial-listen: cannot configure $DEV (check the adapter and permissions)" >&2
    exit 1
fi

: > "$LOG"
setsid sh -c "exec cat '$DEV' >>'$LOG' 2>/dev/null" </dev/null >/dev/null 2>&1 &
echo $! > "$PIDFILE"

echo "serial-listen: capturing $DEV -> $LOG (pid $(cat "$PIDFILE"))"
echo "serial-listen: view with  tail -f $LOG ; stop with  ./serial-listen.sh stop"
