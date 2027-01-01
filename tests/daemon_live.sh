#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Exercises the daemon socket without a compositor. The lock child exits
# immediately, and the daemon must not treat that as a covered screen.
set -eu
latch=$1
dir=$(mktemp -d)
export XDG_RUNTIME_DIR=$dir
export XDG_CONFIG_HOME="$dir/config"
export XDG_CONFIG_DIRS=/nonexistent
export HOME="$dir/home"
# The PAM service must exist, whatever this machine has in /etc/pam.d.
export PAM_WRAPPER_SERVICE_DIR="$dir/pam"
mkdir -p "$dir/config/latch" "$dir/home" "$dir/pam"
: >"$dir/pam/latch"
printf 'version: 1\nui:\n  nope: true\n' > "$dir/config/latch/config.yaml"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$dir/no-bus"
unset WAYLAND_DISPLAY || true
"$latch" daemon >"$dir/daemon-live.out" 2>&1 &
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
    cat "$dir/daemon-live.out" >&2 || true
    exit 1
fi
grep -q 'OK unlocked' "$dir/status.out"
if "$latch" lock; then
    echo "lock succeeded before the screen was covered" >&2
    exit 1
fi
sleep 0.4
"$latch" status > "$dir/status.out"
grep -q 'OK unlocked' "$dir/status.out"
mode=$(stat -c %a "$dir/latch/control.sock")
if [ "$mode" != "600" ]; then
    echo "socket mode is $mode" >&2
    exit 1
fi
"$latch" status > "$dir/status.out"
grep -q 'OK unlocked' "$dir/status.out"
set +e
"$latch" lock >"$dir/lock.out" 2>"$dir/lock.err"
lock_rc=$?
set -e
if [ "$lock_rc" -eq 4 ]; then
    echo "broken user config stopped locking" >&2
    cat "$dir/lock.err" >&2
    exit 1
fi
# The system file still applies when the user file is broken.
mkdir -p "$dir/system/latch"
printf 'version: 1\nauth:\n  pam_service: site\n' > "$dir/system/latch/config.yaml"
if ! XDG_CONFIG_DIRS="$dir/system" "$latch" --print-config 2>"$dir/print.err" | grep -q '^auth.pam_service=site$'; then
    echo "a broken user config hid the system config" >&2
    exit 1
fi
grep -q 'using the system configuration' "$dir/print.err"
printf 'version: 1\nidle:\n  timeout_sec: 300\n' > "$dir/idle.yaml"
"$latch" --config "$dir/idle.yaml" --print-config 2>"$dir/idle.err" >/dev/null
grep -q 'idle.timeout_sec is set, but' "$dir/idle.err"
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
"$latch" reload >"$dir/reload.out" 2>"$dir/reload.err"
reload_rc=$?
set -e
if [ "$reload_rc" -ne 1 ]; then
    echo "reload of a broken config should exit 1" >&2
    cat "$dir/reload.out" "$dir/reload.err" >&2
    exit 1
fi

"$latch" daemon
exit 0
