# Changelog

All notable changes to latch are documented here.

The format follows Keep a Changelog, and the version number follows Semantic Versioning.

## 0.0.1 - January 1, 2027

### Added

- Wayland session locker using `ext-session-lock-v1`, Qt 6, and PAM.
- XDG YAML configuration: compiled defaults, a system file, and a sparse user file.
- Settings window, a per-user daemon, and logind sleep and shutdown delay inhibitors.
- Manual pages `latch(1)` and `latch(5)`.
- The daemon reports a lock only after the screen is covered, starts the locker again if it dies, starts the replacement binary after an upgrade, and after a restart keeps watching a locker that is already running.
- A new output is covered while the session is locked, and a removed output no longer keeps the password field hidden.
- PAM fails closed when the current user cannot be resolved, unlocks when the password has expired (`PAM_NEW_AUTHTOK_REQD`), and shows PAM diagnostic text on the lock screen.
- Buffer sizes that would overflow are rejected, and HiDPI buffer scale follows `wl_surface` version 3.
- The lock screen column is centered, and the password field stays in place when a message appears.
- A broken user or system config does not prevent locking. `latch settings` keeps a symlinked config in place and reports a failed save.
- A `/usr` install puts the program with the PAM file, XDG config, autostart entry, and systemd user unit.

### Known limitations

- The build requires GCC 16 or newer and CMake 3.30 or newer.
- The shipped PAM file uses Debian `@include` rules for `common-auth` and `common-account`.
- The test suite runs latch on headless sway. Other compositors with `ext-session-lock-v1` are not tested here.
- Password pages are locked with `mlock` when the kernel allows it. A failure prints a warning. PAM receives a separate copy that is not locked in memory.
