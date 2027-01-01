#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Locker exits before ready during PrepareForSleep: retry, then release.
set -eu
latch=$1
root=$(mktemp -d)
bus_pid=
daemon_pid=
login_pid=
trap 'kill $daemon_pid $login_pid $bus_pid 2>/dev/null || true; rm -rf "$root"' EXIT
unset WAYLAND_DISPLAY || true

export XDG_RUNTIME_DIR="$root/run"
export XDG_CONFIG_HOME="$root/config"
export XDG_CONFIG_DIRS="$root/xdg"
export HOME="$root/home"
mkdir -p "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$XDG_CONFIG_DIRS" "$HOME"
chmod 700 "$XDG_RUNTIME_DIR"

dbus_socket="$root/bus"
dbus-daemon --session --nofork --address="unix:path=$dbus_socket" >"$root/bus.log" 2>&1 &
bus_pid=$!
i=0
until [ -S "$dbus_socket" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || { echo "private bus did not start" >&2; exit 1; }
    sleep 0.05
done
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$dbus_socket"
export LATCH_INHIBIT_FD_FILE="$root/inhibit-fd"
export LATCH_SLEEP_TRIGGER="$root/sleep"
export FAKE_LOCKER_MODE=exit
export FAKE_LOCKER_COUNT="$root/spawns"

python3 "$(dirname "$0")/fake_login1.py" >"$root/login1.log" 2>&1 &
login_pid=$!
i=0
until dbus-send --bus="$DBUS_SYSTEM_BUS_ADDRESS" --print-reply --dest=org.freedesktop.DBus / \
    org.freedesktop.DBus.NameHasOwner string:org.freedesktop.login1 2>/dev/null | grep -q true; do
    i=$((i + 1))
    [ "$i" -lt 200 ] || { echo "fake login1 did not start" >&2; exit 1; }
    sleep 0.05
done

"$latch" daemon >"$root/daemon.log" 2>&1 &
daemon_pid=$!
i=0
while [ "$i" -lt 50 ]; do
    if "$latch" status >/dev/null 2>&1; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

# The daemon takes the delay inhibitor at startup.
i=0
while [ "$i" -lt 50 ]; do
    if [ -f "$LATCH_INHIBIT_FD_FILE" ]; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done
if [ ! -f "$LATCH_INHIBIT_FD_FILE" ]; then
    echo "login1 did not hand out an inhibitor" >&2
    cat "$root/login1.log" "$root/daemon.log" >&2 || true
    exit 1
fi

: >"$LATCH_SLEEP_TRIGGER"
count=0
i=0
while [ "$count" -lt 2 ] && [ "$i" -lt 60 ]; do
    sleep 0.05
    count=$(grep -c 'latch: spawn locker' "$root/daemon.log" || true)
    i=$((i + 1))
done
if [ "$count" -lt 2 ]; then
    echo "locker was not retried after exiting before ready: $count" >&2
    cat "$root/daemon.log" >&2 || true
    exit 1
fi

i=0
while ! grep -q 'releasing sleep delay' "$root/daemon.log" && [ "$i" -lt 160 ]; do
    sleep 0.05
    i=$((i + 1))
done
if ! grep -q 'releasing sleep delay' "$root/daemon.log"; then
    echo "missing release log" >&2
    cat "$root/daemon.log" >&2 || true
    exit 1
fi

kill "$daemon_pid" "$login_pid" 2>/dev/null || true
wait "$daemon_pid" 2>/dev/null || true
echo "sleep retry ok"
