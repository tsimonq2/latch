#!/bin/sh
# Exercises the daemon socket without a compositor. The lock child exits
# immediately, and the daemon must not treat that as a covered screen.
set -eu
latch=$1
dir=$(mktemp -d)
export XDG_RUNTIME_DIR=$dir
export XDG_CONFIG_HOME=/nonexistent
export XDG_CONFIG_DIRS=/nonexistent
export HOME=/nonexistent
unset WAYLAND_DISPLAY || true
"$latch" daemon >/tmp/latch-daemon-live.out 2>&1 &
pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    rm -rf "$dir"
}
trap cleanup EXIT
ready=0
i=0
while [ "$i" -lt 50 ]; do
    if "$latch" status >/tmp/latch-status.out 2>/tmp/latch-status.err; then
        ready=1
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ "$ready" -ne 1 ]; then
    echo "daemon did not answer" >&2
    cat /tmp/latch-daemon-live.out >&2 || true
    exit 1
fi
grep -q 'OK unlocked' /tmp/latch-status.out
if "$latch" lock; then
    echo "lock succeeded before the screen was covered" >&2
    exit 1
fi
sleep 0.4
"$latch" status > /tmp/latch-status.out
grep -q 'OK unlocked' /tmp/latch-status.out
mode=$(stat -c %a "$dir/latch/control.sock")
if [ "$mode" != "600" ]; then
    echo "socket mode is $mode" >&2
    exit 1
fi
"$latch" daemon
exit 0
