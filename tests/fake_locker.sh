#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Fake locker for runtime_lock_test. Modes: ready, hang, exit, crash,
# crash-fail, crash-exit0, hang-replace, hang-then-ready, hang-ignore-term,
# ready-late.
set -eu
mode=${FAKE_LOCKER_MODE:-exit}
ready_fd=3
unlock_fd=4
if [ -n "${FAKE_LOCKER_PIDFILE:-}" ]; then
    printf '%s\n' "$$" >"$FAKE_LOCKER_PIDFILE"
fi
if [ -n "${FAKE_LOCKER_ARGS:-}" ]; then
    printf '%s\n' "$*" >"$FAKE_LOCKER_ARGS"
fi
while [ "$#" -gt 0 ]; do
    case $1 in
        --ready-fd)
            ready_fd=$2
            shift 2
            ;;
        --unlock-fd)
            unlock_fd=$2
            shift 2
            ;;
        *)
            shift
            ;;
    esac
done
count_file=${FAKE_LOCKER_COUNT:-$XDG_RUNTIME_DIR/fake-locker-count}
bump_count() {
    count=0
    if [ -f "$count_file" ]; then
        count=$(cat "$count_file")
    fi
    count=$((count + 1))
    printf '%s\n' "$count" >"$count_file"
    printf '%s\n' "$count"
}
stay() {
    while true; do
        sleep 1
    done
}
# Exit 0, a real unlock, once the daemon asks. Stay if the daemon goes away.
wait_unlock() {
    if [ "$(eval "head -c 1 <&$unlock_fd")" = u ]; then
        exit 0
    fi
    stay
}
case $mode in
    unlockable)
        bump_count >/dev/null
        printf '\n' >&"$ready_fd"
        wait_unlock
        ;;
    file-unlock)
        bump_count >/dev/null
        printf '\n' >&"$ready_fd"
        while [ ! -e "${FAKE_UNLOCK_TRIGGER:-/nonexistent}" ]; do
            sleep 0.05
        done
        rm -f "$XDG_RUNTIME_DIR/latch/locker"
        exit 0
        ;;
    crash-slow-unlockable)
        count=$(bump_count)
        if [ "$count" -eq 1 ]; then
            printf '\n' >&"$ready_fd"
            sleep 0.3
            exit 1
        fi
        sleep 1.5
        printf '\n' >&"$ready_fd"
        wait_unlock
        ;;
    ready)
        bump_count >/dev/null
        printf '\n' >&"$ready_fd"
        stay
        ;;
    ready-then-slow)
        count=$(bump_count)
        if [ "$count" -gt 1 ]; then
            sleep 1.5
            : >"$FAKE_LOCKER_READY_MARK"
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    crash)
        count=$(bump_count)
        printf '\n' >&"$ready_fd"
        if [ "$count" -eq 1 ]; then
            exit 1
        fi
        stay
        ;;
    killed-first)
        # Dies before it is ready, as a locker that crashes while it paints.
        if [ "$(bump_count)" -eq 1 ]; then
            kill -9 "$$"
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    refused)
        # The compositor says that another locker holds the session.
        bump_count >/dev/null
        exit 1
        ;;
    crash-fail)
        count=$(bump_count)
        if [ "$count" -eq 1 ]; then
            printf '\n' >&"$ready_fd"
            exit 1
        fi
        if [ "$count" -eq 2 ]; then
            exit 1
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    crash-exit0)
        count=$(bump_count)
        if [ "$count" -eq 1 ]; then
            printf '\n' >&"$ready_fd"
            exit 1
        fi
        if [ "$count" -eq 2 ]; then
            exit 0
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    hang-replace)
        count=$(bump_count)
        if [ "$count" -eq 1 ]; then
            printf '\n' >&"$ready_fd"
            exit 1
        fi
        if [ "$count" -eq 2 ]; then
            stay
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    hang)
        bump_count >/dev/null
        stay
        ;;
    close-ready)
        eval "exec ${ready_fd}>&-"
        stay
        ;;
    hang-then-ready)
        count=$(bump_count)
        if [ "$count" -eq 1 ]; then
            stay
        fi
        printf '\n' >&"$ready_fd"
        stay
        ;;
    hang-ignore-term)
        bump_count >/dev/null
        trap '' TERM
        stay
        ;;
    ready-late)
        sleep 4
        printf '\n' >&"$ready_fd"
        stay
        ;;
    *)
        exit 1
        ;;
esac
