# Changelog

All notable changes to latch are documented here.

The format follows Keep a Changelog, and the version number follows Semantic Versioning.

## 0.0.1 - December 30, 2026

### Added

- Wayland session locker using `ext-session-lock-v1`, Qt 6, and PAM.
- XDG configuration with a system file as the fallback for a sparse user file.
- Settings window, logind sleep/shutdown delay inhibitor, and a per-user daemon.
- Manual pages `latch(1)` and `latch(5)`.

### Fixed

- A new output is covered while the session is locked, and a removed output no longer keeps the password field hidden.
- The daemon locks again after the screen is unlocked, respawns a crashed locker, survives binary upgrades, and waits until the screen is covered before reporting success. After a restart it keeps watching the locker that is already running.
- PAM fails closed when the current user cannot be resolved, unlocks when a password expires (`PAM_NEW_AUTHTOK_REQD`), surfaces PAM diagnostic errors, and tries to keep its own copy of the password out of swap with `mlock`. That can fail, and latch then prints a warning. PAM receives a separate copy that is not locked in memory.
- Buffer sizes that would overflow are rejected, and HiDPI buffer scale follows `wl_surface` version 3.
- The lock screen column is centered at every size and scale, and the password field stays in place when a message appears.
- A broken config file no longer prevents locking. `latch settings` keeps a symlinked config in place and reports a failed save.
- `cmake --install --prefix` moves the PAM, XDG, and systemd files together with the program.
