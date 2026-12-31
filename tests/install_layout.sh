#!/bin/sh
# Staged install check for one configured prefix.
# Usage: install_layout.sh BUILD_DIR PREFIX SYSCONFDIR UNITDIR BINDIR
set -eu

build=$1
prefix=$2
sysconf=$3
unitdir=$4
bindir=$5

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

DESTDIR=$stage cmake --install "$build" --prefix "$prefix" >/dev/null

need() {
    path=$1
    if [ ! -e "$path" ]; then
        echo "missing $path" >&2
        exit 1
    fi
}

case $unitdir in
    /*) unit_root=$stage$unitdir ;;
    *) unit_root=$stage$prefix/$unitdir ;;
esac

need "$stage$bindir/latch"
need "$stage$sysconf/pam.d/latch"
need "$stage$sysconf/xdg/latch/config.yaml"
need "$stage$sysconf/xdg/autostart/io.github.tsimonq2.latch.desktop"
need "$unit_root/latch.service"

exec_line=$(grep '^ExecStart=' "$unit_root/latch.service")
case $exec_line in
    "ExecStart=$bindir/latch daemon") ;;
    *)
        echo "unexpected ExecStart: $exec_line" >&2
        exit 1
        ;;
esac

if [ ! -x "$stage$bindir/latch" ]; then
    echo "installed binary is not executable: $stage$bindir/latch" >&2
    exit 1
fi

echo "install layout ok for prefix $prefix"
