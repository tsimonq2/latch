latch(5)

# NAME

latch - configuration file

# DESCRIPTION

latch reads YAML. The compiled defaults are the bottom layer. Each
directory in *XDG_CONFIG_DIRS*, default _/etc/xdg_, is applied from last
to first, so the first directory wins. *$XDG_CONFIG_HOME/latch/config.yaml*,
default _~/.config/latch/config.yaml_, wins over the system file.

A key the user file does not set stays on the system value. The settings
window writes only the keys that differ.

*version* must be *1*. Unknown keys are errors.

# KEYS

*auth.pam_service*
	PAM service name. Default _latch_.

*auth.reject_empty*
	Refuse a zero-length password before PAM. Default _true_.

*logind.inhibit_sleep*, *logind.inhibit_shutdown*
	Take a delay inhibitor so the screen is covered before sleep or
	shutdown. Default _true_.

*logind.relock_on_resume*
	Start the locker again if it is gone after resume. Default _true_.

*logind.honor_unlock_signal*
	Treat logind's Unlock signal as permission to drop the lock without
	a password. Default _false_. Any program in the session can send
	that signal.

*idle.timeout_sec*
	Idle lock timeout. *0* leaves idle to the desktop. Default _0_.

*dbus.claim_screensaver*
	Also claim *org.freedesktop.ScreenSaver*. Default _false_.

*ui.form*
	*focused* or *all*. Default _focused_.

*ui.background*, *ui.foreground*, *ui.accent*, *ui.error*
	Colors as _#rrggbb_.

*ui.clock_format*, *ui.date_format*
	strftime patterns.

*ui.outputs*
	Map of output name to a sparse overlay of colors, *image*, and
	*form* (*field* or *clock*). An unknown name is kept and used when
	that output appears.

# EXAMPLE

```
version: 1
ui:
  background: "#1a1c1e"
  prompt: "Password"
```

# SEE ALSO

*latch*(1)
