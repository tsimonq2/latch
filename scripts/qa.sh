#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# One non-interactive pass: warnings, tests, sanitizers, then gcov.
# Uses cmake, make, g++, and gcov. Honors PATH, PKG_CONFIG_PATH, and
# CMAKE_PREFIX_PATH when the build dependencies are not on the default prefix.
set -eu
root=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
jobs=$(nproc)
prefix=${CMAKE_PREFIX_PATH-}

configure() {
    name=$1
    shift
    cmake -S "$root" -B "$root/build-qa/$name" -DCMAKE_BUILD_TYPE=Debug \
        ${prefix:+-DCMAKE_PREFIX_PATH="$prefix"} "$@"
    cmake --build "$root/build-qa/$name" -j"$jobs"
    ctest --test-dir "$root/build-qa/$name" --output-on-failure
}

configure strict -DLATCH_WARNINGS_AS_ERRORS=ON
configure san -DLATCH_SANITIZERS=ON -DLATCH_WARNINGS_AS_ERRORS=ON
configure cov -DLATCH_COVERAGE=ON -DLATCH_WARNINGS_AS_ERRORS=ON

python3 - "$root/build-qa/cov" <<'PY'
import gzip, json, pathlib, subprocess, sys
build = pathlib.Path(sys.argv[1])
objects = [p for p in build.rglob("*.o")
           if "/src/" in str(p) and "proto" not in str(p) and "autogen" not in str(p) and "mocs_" not in str(p)]
if not objects:
    sys.exit("no source objects for coverage")
for obj in objects:
    subprocess.run(["gcov", "--json-format", "-o", str(obj.parent), obj.name], cwd=obj.parent, check=True, capture_output=True)
notes = list(build.rglob("*.gcov.json.gz")) + [p for p in build.rglob("*.gcov.json") if not str(p).endswith(".gz")]
lines = covered = 0
seen = set()
for path in notes:
    raw = gzip.open(path, "rt").read() if path.name.endswith(".gz") else path.read_text()
    data = json.loads(raw)
    for file in data.get("files", []):
        name = file.get("file", "")
        if "/src/" not in name or not name.endswith(".cpp") or name in seen:
            continue
        seen.add(name)
        for line in file.get("lines", []):
            lines += 1
            if line.get("count", 0) > 0:
                covered += 1
if lines == 0:
    sys.exit("no source lines in gcov json")
percent = 100.0 * covered / lines
print(f"src line coverage {covered}/{lines} = {percent:.1f}%")
# The floor is the suite we have: protocol, PAM, and logind error paths
# stay outside a unit test. Do not lower it to hide a regression.
floor = 55.0
if percent + 0.05 < floor:
    sys.exit(f"coverage {percent:.1f}% is under {floor:.0f}%")
PY
