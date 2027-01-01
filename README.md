# latch

latch locks a Wayland session. It speaks `ext-session-lock-v1`, draws with Qt 6, and checks the password with PAM.

Configuration is YAML under the XDG base directory rules: the system file is the fallback, and the user file only stores what it overrides.

## Requirements

The compositor must offer `ext-session-lock-v1`. The test suite runs latch on headless sway. Other compositors with that protocol should work, but are not tested here. Without the protocol, latch exits with status 3 and does not lock.

The build requires GCC 16 or newer, CMake 3.30 or newer, and `scdoc`. It uses Qt 6 (Widgets and DBus), yaml-cpp, PAM, Wayland, and xkbcommon, and libsystemd when it is present. On Debian unstable or a current Ubuntu development release:

```
apt install g++-16 cmake make pkg-config scdoc qt6-base-dev libyaml-cpp-dev \
    libpam0g-dev libwayland-dev libwayland-bin libxkbcommon-dev libsystemd-dev
```

## Build

```
export CC=gcc-16 CXX=g++-16
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
ctest --test-dir build --output-on-failure
```

`./scripts/qa.sh` also runs the sanitizers and measures coverage. Some tests are skipped, or check less, without `libpam-wrapper`, `sway`, `grim`, `wtype`, `dbus-daemon`, and the Python modules `dbus` and `gi`.

## Install

```
sudo cmake --install build
```

A prefix of `/usr` installs PAM, the XDG config, and autostart under `/etc`. Other prefixes use the GNU sysconfdir for that prefix. The systemd user unit is installed to `lib/systemd/user`, or to `systemduserunitdir` from pkg-config when the prefix is `/usr`. `CMAKE_INSTALL_SYSCONFDIR` and `LATCH_SYSTEMD_USER_UNIT_DIR` change both places.

PAM only reads `/etc/pam.d` and its own vendor directory. After an install to another prefix, copy `latch` from that prefix's `pam.d` there.

The shipped PAM file `data/pam/latch` uses `@include common-auth` and `@include common-account`, which exist on Debian and its derivatives. On other systems, replace it with a file that names their PAM stack. Without a working PAM service nobody can unlock the session.

**Test the first lock while you can still log in on another console.** Every wrong password counts as a failed login. If the PAM stack uses `pam_faillock` or a similar module, a few wrong passwords lock the account for a while, and latch then refuses the right password too.

## Use

On LXQt, set the Wayland lock command to `latch`. `latch settings` edits the user file. The daemon, which covers the screen before sleep, starts from the autostart entry or from the systemd user unit `latch.service`. The reference is `man latch` and `man 5 latch`.

## Security

Report a vulnerability by mail to Simon Quigley <simon@tsimonq2.net> instead of in a public issue.

This repository is the upstream project. Distribution packages are maintained separately.

## License

latch is free software under the GNU General Public License, version 3 or later (`GPL-3.0-or-later`). See `COPYING`.
