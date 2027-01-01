#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Real locker on headless sway: the column is centred at scale 1 and 2, a wrong
# password keeps the session locked, and the right one unlocks it.
# Usage: sway_screen.sh LATCH [LD_PRELOAD PAM_MATRIX]
set -eu
latch=$1
preload=${2:-}
matrix=${3:-}
for tool in sway grim python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "$tool is not installed"; exit 77; }
done
root=$(mktemp -d)
pids=
trap 'for pid in $pids; do kill -9 "$pid" 2>/dev/null || true; done; rm -rf "$root"' EXIT
export HOME="$root/home" XDG_RUNTIME_DIR="$root/run" XDG_CONFIG_HOME="$root/config" XDG_CONFIG_DIRS="$root/xdg"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/no-bus" PAM_WRAPPER_SERVICE_DIR="$root/pam"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY SWAYSOCK || true
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$root/pam"
chmod 700 "$XDG_RUNTIME_DIR"
: >"$root/pam/latch"
if [ -n "$matrix" ]; then
    printf 'auth required %s\naccount required %s\n' "$matrix" "$matrix" >"$root/pam/latch"
    printf '%s:secret:latch\n' "$(id -un)" >"$root/passdb"
fi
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
# start RESOLUTION SCALE: a fresh compositor with a locked session.
start() {
    rm -rf "$XDG_RUNTIME_DIR"/wayland-* "$root/ready"
    unset WAYLAND_DISPLAY
    printf 'output HEADLESS-1 resolution %s scale %s\nxwayland disable\n' "$1" "$2" >"$root/sway.conf"
    sway -c "$root/sway.conf" >"$root/sway.log" 2>&1 &
    sway=$!
    pids="$pids $sway"
    wait_for 'ls "$XDG_RUNTIME_DIR"/wayland-? >/dev/null 2>&1'
    WAYLAND_DISPLAY=$(basename "$(ls "$XDG_RUNTIME_DIR"/wayland-? | head -n 1)")
    export WAYLAND_DISPLAY
    mkfifo "$root/ready"
    if [ -n "$preload" ]; then
        # exec keeps $! the pid of latch itself.
        (exec env LD_PRELOAD="$preload" PAM_WRAPPER=1 PAM_MATRIX_PASSWD="$root/passdb" \
            "$latch" --require-lock --ready-fd 7 lock 7>"$root/ready" 2>"$root/latch.log") &
    else
        "$latch" --require-lock --ready-fd 7 lock 7>"$root/ready" 2>"$root/latch.log" &
    fi
    locker=$!
    pids="$pids $locker"
    timeout 20 head -c 1 "$root/ready" >"$root/ready.out" || fail "the locker never became ready"
    [ "$(wc -c <"$root/ready.out")" -eq 1 ] || fail "the locker never became ready"
}
finish() {
    kill -9 "$locker" "$sway" 2>/dev/null || true
    wait "$locker" "$sway" 2>/dev/null || true
}
# box RRGGBB: the horizontal extent of that colour, as "LEFT RIGHT WIDTH".
box() {
    grim -t ppm "$root/shot.ppm" || fail "grim failed"
    python3 - "$root/shot.ppm" "$1" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
want = bytes.fromhex(sys.argv[2])
fields = data.split(None, 4)
width, height = int(fields[1]), int(fields[2])
pixels = data[len(data) - width * height * 3:]
xs = set()
for y in range(height):
    row = pixels[y * width * 3:(y + 1) * width * 3]
    at = row.find(want)
    while at >= 0:
        if at % 3 == 0:
            xs.add(at // 3)
            at = row.find(want, at + 3)
        else:
            at = row.find(want, at + 1)
print(min(xs), max(xs), width) if xs else print("none")
PY
}
expect_column() {
    set -- $(box 4c8dff) "$@"
    [ "$#" -eq 5 ] || fail "the password field is not on the screen"
    [ "$1" -eq "$4" ] && [ "$2" -eq "$5" ] || fail "the column is at $1-$2, expected $4-$5"
}

start 2560x1440 2
expect_column 860 1699
finish
start 1280x720 1
expect_column 430 849
if [ -z "$matrix" ] || ! command -v wtype >/dev/null 2>&1; then
    echo "layout ok; pam_wrapper or wtype is missing, so no password was typed"
    exit 0
fi
[ "$(box ffb4ab)" = none ] || fail "an error is shown before any password"
# wtype adds a new keyboard each time. Wait before typing: a key pressed before
# the locker has bound that keyboard is not input for it.
wtype -s 500 wrong -k Return
wait_for '[ "$(box ffb4ab)" != none ]'
kill -0 "$locker" || fail "a wrong password ended the locker"
wtype -s 500 secret -k Return
n=0
while kill -0 "$locker" 2>/dev/null; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "the right password did not unlock"
    sleep 0.1
done
rc=0
wait "$locker" || rc=$?
[ "$rc" -eq 0 ] || fail "the locker exited $rc after the right password"
[ "$(box 4c8dff)" = none ] || fail "the lock screen is still shown"
echo "sway screen ok"
