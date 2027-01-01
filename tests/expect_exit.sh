#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Requires one exit code and one message, so that an unrelated failure cannot
# pass for the intended one. Usage: expect_exit.sh CODE MESSAGE COMMAND...
set -u
code=$1
message=$2
shift 2
output=$("$@" 2>&1)
got=$?
case $output in
    *"$message"*) found=1 ;;
    *) found=0 ;;
esac
if [ "$got" -ne "$code" ] || [ "$found" -eq 0 ]; then
    echo "wanted exit $code with: $message" >&2
    echo "got exit $got with: $output" >&2
    exit 1
fi
