# Changelog

All notable changes to latch are documented here.

The format follows Keep a Changelog, and the version number follows Semantic Versioning.

## [0.1.0] - unreleased

### Added

- Wayland session locker using `ext-session-lock-v1`, Qt 6, and PAM.

### Fixed

- A new output is covered while the session is locked, and a removed output no longer keeps the password field hidden.
- The daemon locks again after the screen is unlocked, and it does not treat a crashed locker as ready.
- PAM fails closed when the current user cannot be resolved, and the password is wiped.
- Buffer sizes that would overflow are rejected, and HiDPI buffer scale follows `wl_surface` version 3.
- XDG configuration with a system file as the fallback for a sparse user file.
- Settings window, logind sleep inhibit, and a per-user daemon.
- Manual pages `latch(1)` and `latch(5)`.
