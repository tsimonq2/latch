#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# The build asks for C++26, and CMake 3.30 is the first version that can pass
# that on to GCC. The README must name the version that the build requires.
# Usage: cmake_version.sh SOURCE_DIR
set -eu
build=$(sed -n 's/^cmake_minimum_required(VERSION \([0-9.]*\)).*/\1/p' "$1/CMakeLists.txt")
readme=$(sed -n 's/.*CMake \([0-9][0-9.]*[0-9]\) or newer.*/\1/p' "$1/README.md")
if [ -z "$build" ] || [ "$(printf '%s\n' 3.30 "$build" | sort -V | head -n 1)" != 3.30 ]; then
    echo "CMakeLists.txt accepts CMake '$build', which cannot build C++26 with GCC" >&2
    exit 1
fi
if [ "$readme" != "$build" ]; then
    echo "README.md names CMake '$readme', and CMakeLists.txt requires $build" >&2
    exit 1
fi
