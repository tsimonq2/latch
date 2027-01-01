latch(5) ["latch 0.0.1" "latch 0.0.1"]

# NAME

latch - configuration file

# DESCRIPTION

latch reads YAML. The compiled defaults are the bottom layer. Each
directory in *XDG_CONFIG_DIRS*, default _/etc/xdg_, is applied from last
to first, so the first directory wins. *$XDG_CONFIG_HOME/latch/config.yaml*,
default _~/.config/latch/config.yaml_, wins over the system file.

A key the user file does not set stays on the system value. The settings
window writes only the keys that differ.

*version* must be *1*. Unknown keys are errors, and so is a file larger than
256 KiB.

A broken file does not stop latch from locking. latch prints the error, and
uses the system files alone when the user file is broken, or the user file
alone when a system file is broken. When neither works it uses the compiled
defaults. A file given with *--config* is not replaced this way. An error in
it is fatal.

latch trusts the config of the user who runs it, including the PAM service that
it names.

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
	Unlock without a password when logind sends its Unlock signal.
	Default _false_. Any program that may run *loginctl unlock-session*
	for this session can then unlock it.

*logind.emit_unlock_signal*
	After a password succeeds, call logind's *Unlock* method. Default
	_false_.

*auth.fail_delay_ms*
	Milliseconds to wait after a rejected password before another try
	is accepted, up to _10000_. Default _0_.

*idle.timeout_sec*, *dbus.claim_screensaver*, *ui.reveal*, *ui.intro*,
*ui.cursor_hide_ms*
	Accepted so an existing file still loads. Latch does not act on them,
	and prints a warning when one is set.

*ui.form*
	*focused* or *all*. Default _focused_.

*ui.background*, *ui.foreground*, *ui.accent*, *ui.error*
	Colors as _#rrggbb_.

*ui.clock_format*, *ui.date_format*
	strftime patterns.

*ui.prompt*
	Text in the empty password field. Default _Password_.

*ui.fail_text*
	Text after a rejected password when PAM gives no reason. Default _Try
	again_. PAM usually gives one, and that is shown instead.

*ui.other_output_text*
	Text on an output that does not show the password field. Default
	_Unlock on the keyboard screen_.

*ui.font*
	Font family. The default is the font of the system.

*ui.image*
	Path of a background image. It is stretched to the size of the output.
	A file that cannot be read leaves *ui.background* visible. There is no
	image by default.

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
