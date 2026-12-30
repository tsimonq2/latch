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
    hang)
        while true; do
            sleep 1
        done
        ;;
    *)
        exit 1
        ;;
esac
