#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# latch lock must not report success unless the daemon said the screen is
# covered. With no compositor, a direct lock attempt exits 5, which shows that
# the fallback ran. Usage: direct_lock.sh LATCH
set -eu
latch=$1
here=$(cd "$(dirname "$0")" && pwd)
root=$(mktemp -d)
daemon=
stop() {
    if [ -n "$daemon" ]; then
        kill "$daemon" 2>/dev/null || true
        wait "$daemon" 2>/dev/null || true
        daemon=
    fi
}
trap 'stop; rm -rf "$root"' EXIT
export HOME="$root/home" XDG_RUNTIME_DIR="$root/run" XDG_CONFIG_HOME="$root/config" XDG_CONFIG_DIRS="$root/xdg"
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$root/no-bus" PAM_WRAPPER_SERVICE_DIR="$root/pam"
unset WAYLAND_DISPLAY WAYLAND_SOCKET || true
mkdir -p "$HOME" "$XDG_RUNTIME_DIR" "$root/pam"
chmod 700 "$XDG_RUNTIME_DIR"
: >"$root/pam/latch"
sock=$XDG_RUNTIME_DIR/latch/control.sock

fail() {
    echo "$1" >&2
    cat "$root/err" >&2 2>/dev/null || true
    exit 1
}
start() {
    stop
    rm -f "$sock"
    python3 "$here/fake_daemon.py" "$1" &
    daemon=$!
    n=0
    until [ -S "$sock" ]; do
        n=$((n + 1))
        [ "$n" -lt 100 ] || fail "fake daemon did not start"
        sleep 0.05
    done
}
# expect MODE EXIT MIN_SECONDS MAX_SECONDS
expect() {
    begin=$(date +%s)
    rc=0
    "$latch" lock >"$root/out" 2>"$root/err" || rc=$?
    took=$(($(date +%s) - begin))
    [ "$rc" -eq "$2" ] || fail "$1: exit $rc, expected $2"
    [ "$took" -ge "$3" ] && [ "$took" -le "$4" ] || fail "$1: took ${took}s, expected $3 to $4"
}

start error
expect error 5 0 3
grep -q 'ERR lock failed' "$root/err" || fail "the daemon error was not shown"
start truncated
expect truncated 5 0 3
start slow
expect slow 0 0 3
start busy
n=0
until [ -e "$sock.full" ]; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || fail "the accept queue was not filled"
    sleep 0.05
done
expect busy 0 0 4
start silent
expect silent 5 7 10
grep -q 'did not answer' "$root/err" || fail "the timeout was not shown"
stop
# The socket file is left behind, and nothing listens on it.
expect stale 5 0 3
start long
"$latch" status >"$root/out" 2>"$root/err" || fail "long reply was refused"
[ "$(wc -c <"$root/out")" -eq 2008 ] || fail "long reply was cut to $(wc -c <"$root/out") bytes"
echo "direct lock ok"
