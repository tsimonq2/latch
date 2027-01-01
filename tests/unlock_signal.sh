#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# logind's Unlock signal: ignored by default, and forwarded to the running
# locker when honor_unlock_signal is set. No second locker may start.
# Usage: unlock_signal.sh DAEMON_DRIVER LATCH
set -eu
driver=$1
latch=$2
here=$(cd "$(dirname "$0")" && pwd)
root=$(mktemp -d)
pids=
locker_pids=
export FAKE_LOCKER_PIDFILE="$root/locker.pid"
cleanup() {
    for pid in $pids $locker_pids; do kill "$pid" 2>/dev/null || true; done
    if [ -f "$FAKE_LOCKER_PIDFILE" ]; then
        kill "$(cat "$FAKE_LOCKER_PIDFILE")" 2>/dev/null || true
    fi
    rm -rf "$root"
}
trap cleanup EXIT

export HOME="$root/home" XDG_RUNTIME_DIR="$root/run"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/bus"
export LATCH_INHIBIT_FD_FILE="$root/inhibit" LATCH_UNLOCK_TRIGGER="$root/unlock"
export LATCH_DISPLAY_PATH=/org/freedesktop/login1/session/_1
export FAKE_LOCKER_COUNT="$root/spawns"
unset XDG_SESSION_ID || true
mkdir -p "$HOME" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"

fail() {
    echo "$1" >&2
    cat "$root"/*.log >&2 || true
    exit 1
}
wait_for() {
    n=0
    until eval "$1"; do
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "timed out: $1"
        sleep 0.05
    done
}
status_is() { [ "$("$latch" status 2>/dev/null | cut -d' ' -f1-2)" = "$1" ]; }
send_unlock() {
    : >"$LATCH_UNLOCK_TRIGGER"
    wait_for '[ ! -e "$LATCH_UNLOCK_TRIGGER" ]'
}
start() {
    rm -f "$FAKE_LOCKER_COUNT" "$root/run/latch/locker"
    "$driver" "$here/fake_locker.sh" >/dev/null 2>>"$root/daemon.log" &
    daemon=$!
    pids="$pids $daemon"
    wait_for 'status_is "OK unlocked"'
}

dbus-daemon --session --nofork --address="$DBUS_SYSTEM_BUS_ADDRESS" >"$root/bus.log" 2>&1 &
pids="$pids $!"
wait_for '[ -S "$root/bus" ]'
python3 "$here/fake_login1.py" >"$root/login1.out" 2>"$root/login1.log" &
pids="$pids $!"
wait_for 'dbus-send --bus="$DBUS_SYSTEM_BUS_ADDRESS" --print-reply --dest=org.freedesktop.DBus / \
    org.freedesktop.DBus.NameHasOwner string:org.freedesktop.login1 2>/dev/null | grep -q true'

# Default: the signal is ignored and the session stays locked.
export FAKE_LOCKER_MODE=unlockable
start
"$latch" lock || fail "lock failed"
send_unlock
sleep 0.5
status_is "OK locked" || fail "the default honored an unlock signal"
kill "$daemon"
wait "$daemon" 2>/dev/null || true
if [ -f "$FAKE_LOCKER_PIDFILE" ]; then
    kill "$(cat "$FAKE_LOCKER_PIDFILE")" 2>/dev/null || true
fi
rm -f "$FAKE_LOCKER_PIDFILE"

# Opted in: the same locker unlocks.
export LATCH_HONOR_UNLOCK=1
start
"$latch" lock || fail "lock failed"
send_unlock
# Record the locker pid in case the unlock fails and cleanup has to stop it.
[ -f "$FAKE_LOCKER_PIDFILE" ] && locker_pids="$locker_pids $(cat "$FAKE_LOCKER_PIDFILE")"
wait_for 'status_is "OK unlocked"'
sleep 0.5
[ "$(cat "$FAKE_LOCKER_COUNT")" = 1 ] || fail "a second locker started after the unlock"
kill "$daemon"
wait "$daemon" 2>/dev/null || true

# Opted in while the replacement is not covering yet: it unlocks once it is.
export FAKE_LOCKER_MODE=crash-slow-unlockable
start
"$latch" lock || fail "lock failed"
wait_for 'status_is "OK recovering"'
send_unlock
wait_for 'status_is "OK unlocked"'
sleep 0.5
[ "$(cat "$FAKE_LOCKER_COUNT")" = 2 ] || fail "recovery continued after the unlock"
echo "unlock signal ok"
