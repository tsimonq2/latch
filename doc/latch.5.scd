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
	Treat logind's Unlock signal as permission to unlock the active
	session lock without a password. Default _false_. The signal is
	emitted by systemd-logind, which a caller such as *loginctl
	unlock-session* can ask for.

*logind.emit_unlock_signal*
	After a password succeeds, call logind's *Unlock* method. Default
	_false_.

*auth.fail_delay_ms*
	Milliseconds to wait after a rejected password before another try
	is accepted (0 to 10000). Default _0_.

*idle.timeout_sec*, *dbus.claim_screensaver*, *ui.reveal*, *ui.intro*,
*ui.cursor_hide_ms*
	Accepted so an existing file still loads. Latch does not act on them.

*ui.form*
	*focused* or *all*. Default _focused_.

*ui.prompt*
	Placeholder text shown inside the password field. Default _Password_.

*ui.fail_text*
	Text shown after a wrong password when PAM gives no more specific
	message. Default _Try again_.

*ui.other_output_text*
	Text shown on unfocused outputs when *ui.form* is _focused_. Default
	_Unlock on the keyboard screen_.

*ui.font*
	Font family name, or empty for the system default font.

*ui.image*
	Path to a background image, scaled to cover the output while
	preserving aspect ratio. Default empty.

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
