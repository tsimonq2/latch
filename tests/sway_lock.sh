#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Real locker on headless sway. A second locker must be refused with a clear
# message while the first keeps the session. Usage: sway_lock.sh LATCH
set -eu
latch=$1
here=$(cd "$(dirname "$0")" && pwd)
command -v sway >/dev/null 2>&1 || { echo "sway is not installed"; exit 77; }
root=$(mktemp -d)
pids=
trap 'for pid in $pids; do kill "$pid" 2>/dev/null || true; done; rm -rf "$root"' EXIT
export HOME="$root/home" XDG_RUNTIME_DIR="$root/run" XDG_CONFIG_HOME="$root/config" XDG_CONFIG_DIRS="$root/xdg"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/no-bus" PAM_WRAPPER_SERVICE_DIR="$root/pam"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY SWAYSOCK || true
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$root/pam"
chmod 700 "$XDG_RUNTIME_DIR"
: >"$root/pam/latch"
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
        sleep 0.1
    done
}
printf 'output HEADLESS-1 resolution 1280x720\nxwayland disable\n' >"$root/sway.conf"
sway -c "$root/sway.conf" >"$root/sway.log" 2>&1 &
pids="$pids $!"
wait_for 'ls "$XDG_RUNTIME_DIR"/wayland-? >/dev/null 2>&1'
WAYLAND_DISPLAY=$(basename "$(ls "$XDG_RUNTIME_DIR"/wayland-? | head -n 1)")
export WAYLAND_DISPLAY

mkfifo "$root/ready"
"$latch" --require-lock --ready-fd 7 lock 7>"$root/ready" 2>"$root/first.log" &
first=$!
pids="$pids $first"
timeout 15 head -c 1 "$root/ready" >"$root/ready.out" || fail "the first locker never became ready"
[ "$(wc -c <"$root/ready.out")" -eq 1 ] || fail "the first locker never became ready"

python3 "$here/fake_daemon.py" error &
fake=$!
pids="$pids $fake"
wait_for '[ -S "$XDG_RUNTIME_DIR/latch/control.sock" ]'
rc=0
timeout 15 "$latch" lock 2>"$root/second.log" || rc=$?
[ "$rc" -eq 1 ] || fail "the second locker exited $rc, expected 1"
grep -q 'another locker already holds the session' "$root/second.log" || fail "the refusal was not explained"
kill -0 "$first" || fail "the first locker did not survive"

# A real daemon that starts now watches the direct locker, and replaces it when
# it dies, because the compositor stays locked.
kill "$fake"
wait "$fake" 2>/dev/null || true
rm -f "$XDG_RUNTIME_DIR/latch/control.sock"
"$latch" daemon 2>"$root/daemon.log" &
pids="$pids $!"
wait_for '"$latch" status 2>/dev/null | grep -q "^OK locked"'
record=$XDG_RUNTIME_DIR/latch/locker
[ "$(cut -d" " -f1 "$record")" = "$first" ] || fail "the daemon does not watch the direct locker"
[ "$(cut -d" " -f4 "$record")" = covered ] || fail "the direct locker did not record its coverage"
grep -q 'spawn locker' "$root/daemon.log" && fail "the daemon started a second locker"
kill -9 "$first"
wait_for '[ "$(cut -d" " -f1 "$record")" != "$first" ] && [ "$(cut -d" " -f4 "$record")" = covered ]'
wait_for '"$latch" status 2>/dev/null | grep -q "^OK locked"'
second=$(cut -d" " -f1 "$record")
pids="$pids $second"
"$latch" status | grep -q '^OK locked' || fail "the session is not covered by the replacement"
kill -0 "$second" || fail "the replacement is not running"
echo "sway lock ok"
