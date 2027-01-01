#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

set -eu
test_bin=$1
root=$(mktemp -d)
pids=
trap 'kill $pids 2>/dev/null || true; rm -rf "$root"' EXIT
dbus-daemon --session --nofork --address="unix:path=$root/bus" >"$root/bus.log" 2>&1 &
pids=$!
i=0
until [ -S "$root/bus" ]; do
    i=$((i + 1))
    [ "$i" -lt 100 ] || { echo "private bus did not start" >&2; exit 1; }
    sleep 0.05
done
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/bus"
export LATCH_INHIBIT_FD_FILE="$root/inhibit-fd"
unset XDG_SESSION_ID || true
export LATCH_DISPLAY_PATH=/org/freedesktop/login1/session/_1
export LATCH_DISPLAY_PATH_FILE="$root/display-path"
printf '%s\n' "$LATCH_DISPLAY_PATH" >"$LATCH_DISPLAY_PATH_FILE"

export LATCH_HINT_DELAY=3
export LATCH_HINT_FILE="$root/hints"
python3 "$(dirname "$0")/fake_login1.py" >"$root/login1.log" 2>&1 &
pids="$pids $!"
i=0
while [ "$i" -lt 50 ]; do
    if dbus-send --bus="$DBUS_SYSTEM_BUS_ADDRESS" --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner string:org.freedesktop.login1 2>/dev/null | grep -q true; then
        break
    fi
    i=$((i + 1))
    sleep 0.05
done

export LATCH_EXPECT_SESSION=/org/freedesktop/login1/session/_1
"$test_bin"

printf '/\n' >"$LATCH_DISPLAY_PATH_FILE"
unset LATCH_EXPECT_SESSION
"$test_bin"

printf '%s\n' /org/freedesktop/login1/session/_1 >"$LATCH_DISPLAY_PATH_FILE"
: >"$LATCH_HINT_FILE"
export LATCH_CHECK_HINT=1
"$test_bin"

echo "logind display fallback ok"
