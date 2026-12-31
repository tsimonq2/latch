#!/bin/sh
# Staged install check for one configured prefix.
# Usage: install_layout.sh BUILD_DIR PREFIX SYSCONFDIR UNITDIR BINDIR [SOURCE_DIR]
set -eu

build=$1
prefix=$2
sysconf=$3
unitdir=$4
bindir=$5
source_dir=${6:-}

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

# cmake --install --prefix must relocate PAM and XDG files with the binary.
other=/usr
if [ "$prefix" = "/usr" ]; then
    other=/usr/local
fi
other_stage=$(mktemp -d)
trap 'rm -rf "$stage" "$other_stage"' EXIT
DESTDIR=$other_stage cmake --install "$build" --prefix "$other" >/dev/null
if [ "$other" = "/usr" ]; then
    other_sysconf=/etc
else
    other_sysconf=$other/etc
fi
need "$other_stage$other/bin/latch"
need "$other_stage$other_sysconf/pam.d/latch"
need "$other_stage$other_sysconf/xdg/latch/config.yaml"
need "$other_stage$other_sysconf/xdg/autostart/io.github.tsimonq2.latch.desktop"
case $unitdir in
    /*) other_unit=$other_stage$other/lib/systemd/user ;;
    *) other_unit=$other_stage$other/$unitdir ;;
esac
need "$other_unit/latch.service"
other_exec=$(grep '^ExecStart=' "$other_unit/latch.service")
case $other_exec in
    "ExecStart=$other/bin/latch daemon") ;;
    *)
        echo "ExecStart did not follow --prefix $other: $other_exec" >&2
        exit 1
        ;;
esac
if [ -e "$other_stage$sysconf/pam.d/latch" ] && [ "$other_sysconf" != "$sysconf" ]; then
    echo "PAM file stayed at the configure prefix after --prefix $other" >&2
    exit 1
fi

if [ -n "$source_dir" ]; then
    sys_build=$(mktemp -d)
    trap 'rm -rf "$stage" "$other_stage" "$sys_build"' EXIT
    cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[^=]*=//p' "$build/CMakeCache.txt" | head -n 1)
    cc=$(sed -n 's/^CMAKE_C_COMPILER:[^=]*=//p' "$build/CMakeCache.txt" | head -n 1)
    cmake -S "$source_dir" -B "$sys_build" -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/opt/latch-sysconf \
        ${cc:+-DCMAKE_C_COMPILER=$cc} ${cxx:+-DCMAKE_CXX_COMPILER=$cxx} >/dev/null
    cmake --build "$sys_build" -j"$(nproc)" >/dev/null
    sys_stage=$(mktemp -d)
    trap 'rm -rf "$stage" "$other_stage" "$sys_build" "$sys_stage"' EXIT
    DESTDIR=$sys_stage cmake --install "$sys_build" --prefix /usr >/dev/null
    need "$sys_stage/opt/latch-sysconf/pam.d/latch"
    need "$sys_stage/opt/latch-sysconf/xdg/latch/config.yaml"
    need "$sys_stage/opt/latch-sysconf/xdg/autostart/io.github.tsimonq2.latch.desktop"
    if [ -e "$sys_stage/etc/pam.d/latch" ]; then
        echo "explicit sysconfdir was replaced with /etc" >&2
        exit 1
    fi
fi

echo "install layout ok for prefix $prefix"
