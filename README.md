# latch

latch locks a Wayland session. It speaks `ext-session-lock-v1`, draws with Qt 6, and checks the password with PAM.

The build requires GCC 16. Configuration is YAML under the XDG base directory rules: the system file is the fallback, and the user file only stores what it overrides.

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
./scripts/qa.sh
```

On LXQt, set the Wayland lock command to `latch`. `latch settings` edits the user file. The reference is `man latch` and `man latch.5`.

The shipped PAM file `data/pam/latch` uses Debian-specific `@include common-auth` and `@include common-account`. Install a matching PAM stack, or replace that file, on other systems.

A prefix of `/usr` installs PAM, the XDG config, and autostart under `/etc`. Other prefixes use the GNU sysconfdir for that prefix. The systemd user unit is installed to `lib/systemd/user`, or to `systemduserunitdir` from pkg-config when the prefix is `/usr`.

This repository is the upstream project. Distribution packages are maintained separately.
