#!/bin/sh
# Exercises the daemon socket without a compositor. The lock child exits
# immediately, and the daemon must not treat that as a covered screen.
set -eu
latch=$1
dir=$(mktemp -d)
export XDG_RUNTIME_DIR=$dir
export XDG_CONFIG_HOME="$dir/config"
export XDG_CONFIG_DIRS=/nonexistent
export HOME="$dir/home"
mkdir -p "$dir/config/latch" "$dir/home"
printf 'version: 1\nui:\n  nope: true\n' > "$dir/config/latch/config.yaml"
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
"$latch" status > /tmp/latch-status.out
grep -q 'OK unlocked' /tmp/latch-status.out
set +e
"$latch" lock >/tmp/latch-lock.out 2>/tmp/latch-lock.err
lock_rc=$?
set -e
if [ "$lock_rc" -eq 4 ]; then
    echo "broken user config stopped locking" >&2
    cat /tmp/latch-lock.err >&2
    exit 1
fi
set +e
"$latch" --config "$dir/missing.yaml" lock
explicit_rc=$?
set -e
if [ "$explicit_rc" -ne 4 ]; then
    echo "explicit missing config should exit 4" >&2
    exit 1
fi
printf 'version: 1\nui:\n  nope: true\n' > "$dir/bad.yaml"
set +e
"$latch" --config "$dir/bad.yaml" lock
bad_rc=$?
set -e
if [ "$bad_rc" -ne 4 ]; then
    echo "explicit invalid config should exit 4" >&2
    exit 1
fi
set +e
"$latch" reload >/tmp/latch-reload.out 2>/tmp/latch-reload.err
reload_rc=$?
set -e
if [ "$reload_rc" -ne 1 ]; then
    echo "reload of a broken config should exit 1" >&2
    cat /tmp/latch-reload.out /tmp/latch-reload.err >&2
    exit 1
fi

"$latch" daemon
exit 0
