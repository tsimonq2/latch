#!/bin/sh
# Exercises the daemon socket without a compositor or system bus.
# The lock child exits immediately, so locking must fail rather than reporting success.
set -eu
latch=$1
dir=$(mktemp -d)
export XDG_RUNTIME_DIR=$dir
export XDG_CONFIG_HOME=$dir/cfg
export XDG_CONFIG_DIRS=/nonexistent
export HOME=$dir/home
export DBUS_SYSTEM_BUS_ADDRESS=unix:path=/nonexistent
unset WAYLAND_DISPLAY || true
mkdir -p "$XDG_CONFIG_HOME/latch" "$HOME"
"$latch" daemon >"$dir/daemon.out" 2>&1 &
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
    if "$latch" status >"$dir/status.out" 2>"$dir/status.err"; then
        ready=1
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ "$ready" -ne 1 ]; then
    echo "daemon did not answer" >&2
    cat "$dir/daemon.out" >&2 || true
    exit 1
fi
grep -q 'OK unlocked' "$dir/status.out"
if "$latch" lock >"$dir/lock.out" 2>"$dir/lock.err"; then
    echo "lock succeeded without a Wayland display" >&2
    exit 1
fi
"$latch" status >"$dir/status.out"
grep -q 'OK unlocked' "$dir/status.out"
mode=$(stat -c %a "$dir/latch/control.sock")
if [ "$mode" != "600" ]; then
    echo "socket mode is $mode" >&2
    exit 1
fi
# Bad user config must cause reload to exit non-zero while leaving status working.
printf 'version: 1\nui:\n  bogus: 1\n' >"$XDG_CONFIG_HOME/latch/config.yaml"
if "$latch" reload >"$dir/reload.out" 2>"$dir/reload.err"; then
    echo "reload succeeded with broken config" >&2
    exit 1
fi
"$latch" status >"$dir/status.out"
grep -q 'OK unlocked' "$dir/status.out"
rm -f "$XDG_CONFIG_HOME/latch/config.yaml"
"$latch" reload >"$dir/reload.out" 2>"$dir/reload.err"
grep -q '^OK$' "$dir/reload.out"
# A second daemon exits 0 cleanly.
"$latch" daemon
exit 0
