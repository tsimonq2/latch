#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

# Staged install checks. The directories are the raw configured values, so a
# relative one must follow --prefix and an absolute one must not.
# Usage: install_layout.sh BUILD_DIR PREFIX SYSCONFDIR UNITDIR UNITDIR_CHOSEN BINDIR SOURCE_DIR
set -eu

build=$1
prefix=$2
sysconfdir=$3
unitdir=$4
unitdir_chosen=$5
bindir=$6
source_dir=$7

root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT

fail() {
    echo "$1" >&2
    exit 1
}
need() { [ -e "$1" ] || fail "missing $1"; }

# under PREFIX DIR: where a configured directory ends up.
under() {
    case $2 in
        /*) echo "$2" ;;
        *) echo "${1%/}/$2" ;;
    esac
}
# The special prefixes of GNUInstallDirs.
sysconf_for() {
    case $2 in
        /*) echo "$2" ;;
        *) case $1 in
            /usr | /) echo "/$2" ;;
            /opt/*) echo "/$2$1" ;;
            *) echo "$1/$2" ;;
        esac ;;
    esac
}

# systemd splits the command at spaces and expands % in it.
service_path() {
    printf '%s' "$1" | sed 's/\\/\\\\/g; s/"/\\"/g; s/%/%%/g'
}

# check_script STAGE SYSCONF UNITDIR EXEC: what latch_install.cmake installs.
check_script() {
    need "$1$2/pam.d/latch"
    need "$1$2/xdg/latch/config.yaml"
    need "$1$2/xdg/autostart/io.github.tsimonq2.latch.desktop"
    [ ! -e "$1$2/xdg/autostart/latch-autostart.desktop" ] || fail "the autostart file kept its source name"
    need "$1$3/latch.service"
    line=$(grep '^ExecStart=' "$1$3/latch.service")
    [ "$line" = "ExecStart=$4 daemon" ] || fail "unexpected $line, wanted $4"
    [ "$(find "$1" -path '*/pam.d/latch' | wc -l)" -eq 1 ] || fail "more than one PAM file in $1"
    [ "$(find "$1" -name latch.service | wc -l)" -eq 1 ] || fail "more than one unit in $1"
}

# The real build, at the configured prefix and at another one.
other=/usr
[ "$prefix" != /usr ] || other=/usr/local
for to in "$prefix" "$other"; do
    stage=$root/full-$(echo "$to" | tr / -)
    DESTDIR=$stage cmake --install "$build" --prefix "$to" >/dev/null
    bin=$(under "$to" "$bindir")
    [ -x "$stage$bin/latch" ] || fail "no executable $stage$bin/latch"
    units=$unitdir
    if [ "$to" != "$prefix" ] && [ "$unitdir_chosen" != ON ]; then
        units=lib/systemd/user
    fi
    check_script "$stage" "$(sysconf_for "$to" "$sysconfdir")" "$(under "$to" "$units")" "\"$(service_path "$bin/latch")\""
    # The manifest names every installed file and nothing else.
    tr -d '\r' <"$build/install_manifest.txt" | sed '/^$/d' | sort >"$root/manifest"
    (cd "$stage" && find . -type f | sed 's/^\.//' | sort) >"$root/installed"
    sed "s|^$stage||" "$root/manifest" | sort | diff - "$root/installed" >&2 || fail "the manifest does not match $to"
done

# A prefix with a percent sign. The unit doubles it, and the check must too.
percent=$root/latch5%
stage=$root/percent
DESTDIR=$stage cmake --install "$build" --prefix "$percent" >/dev/null
bin=$(under "$percent" "$bindir")
units=$unitdir
if [ "$unitdir_chosen" != ON ]; then
    units=lib/systemd/user
fi
check_script "$stage" "$(sysconf_for "$percent" "$sysconfdir")" "$(under "$percent" "$units")" "\"$(service_path "$bin/latch")\""

# Other configurations. Only the install script depends on them, so there is no
# need to build. Usage: variant NAME CMAKE_ARGS...
cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[^=]*=//p' "$build/CMakeCache.txt" | head -n 1)
cc=$(sed -n 's/^CMAKE_C_COMPILER:[^=]*=//p' "$build/CMakeCache.txt" | head -n 1)
variant() {
    name=$1
    shift
    cmake -S "$source_dir" -B "$root/$name" -DCMAKE_BUILD_TYPE=Debug \
        ${cc:+-DCMAKE_C_COMPILER=$cc} ${cxx:+-DCMAKE_CXX_COMPILER=$cxx} "$@" >/dev/null
}
# install_variant NAME PREFIX STAGE
install_variant() {
    DESTDIR=$3 cmake "-DCMAKE_INSTALL_PREFIX=$2" -P "$root/$1/latch_install.cmake" >/dev/null
}

variant relative -DCMAKE_INSTALL_PREFIX=/usr/local -DCMAKE_INSTALL_SYSCONFDIR=conf -DCMAKE_INSTALL_BINDIR=sbin
install_variant relative /usr/local "$root/r1"
check_script "$root/r1" /usr/local/conf /usr/local/lib/systemd/user '"/usr/local/sbin/latch"'
install_variant relative /usr/ "$root/r2"
check_script "$root/r2" /conf /usr/lib/systemd/user '"/usr/sbin/latch"'
install_variant relative /opt/latch "$root/r3"
check_script "$root/r3" /conf/opt/latch /opt/latch/lib/systemd/user '"/opt/latch/sbin/latch"'
install_variant relative '/srv/a "b" 5%' "$root/r4"
check_script "$root/r4" '/srv/a "b" 5%/conf' '/srv/a "b" 5%/lib/systemd/user' '"/srv/a \"b\" 5%%/sbin/latch"'

variant absolute -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/opt/latch-sysconf \
    -DLATCH_SYSTEMD_USER_UNIT_DIR=/etc/systemd/user
for to in /usr /opt/latch; do
    stage=$root/absolute-$(echo "$to" | tr / -)
    install_variant absolute "$to" "$stage"
    check_script "$stage" /opt/latch-sysconf /etc/systemd/user "\"$to/bin/latch\""
done

# systemd must find the installed file behind the quoted path. The unquoted path
# shows that this check notices a wrong one.
if command -v systemd-analyze >/dev/null 2>&1; then
    home="$root/unit dir 5%"
    install_variant relative "$home" ""
    mkdir -p "$home/sbin" "$root/run"
    printf '#!/bin/sh\n' >"$home/sbin/latch"
    chmod +x "$home/sbin/latch"
    unit="$home/lib/systemd/user/latch.service"
    verify() { XDG_RUNTIME_DIR="$root/run" systemd-analyze --user --man=no verify "$1" >"$root/verify" 2>&1; }
    if ! verify "$unit"; then
        cat "$root/verify" >&2
        fail "systemd does not accept the unit"
    fi
    mkdir "$root/bad"
    sed "s|^ExecStart=.*|ExecStart=$home/sbin/latch daemon|" "$unit" >"$root/bad/latch.service"
    if verify "$root/bad/latch.service"; then
        fail "systemd-analyze did not notice an unquoted path"
    fi
fi

echo "install layout ok for prefix $prefix"
