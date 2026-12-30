#!/bin/sh
# Fake locker for runtime_lock_test. Modes: ready, hang, exit.
set -eu
mode=${FAKE_LOCKER_MODE:-exit}
ready_fd=3
while [ "$#" -gt 0 ]; do
    case $1 in
        --ready-fd)
            ready_fd=$2
            shift 2
            ;;
        *)
            shift
            ;;
    esac
done
case $mode in
    ready)
        printf '\n' >&"$ready_fd"
        while true; do
            sleep 1
        done
        ;;
    crash)
        count_file=${FAKE_LOCKER_COUNT:-/tmp/latch-fake-locker-count}
        count=0
        if [ -f "$count_file" ]; then
            count=$(cat "$count_file")
        fi
        count=$((count + 1))
        printf '%s\n' "$count" >"$count_file"
        printf '\n' >&"$ready_fd"
        if [ "$count" -eq 1 ]; then
            exit 1
        fi
        while true; do
            sleep 1
        done
        ;;
    hang)
        while true; do
            sleep 1
        done
        ;;
    *)
        exit 1
        ;;
esac
