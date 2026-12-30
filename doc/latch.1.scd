latch(1)

# NAME

latch - lock a Wayland session

# SYNOPSIS

*latch* [lock] [options]++
*latch* daemon++
*latch* settings++
*latch* status++
*latch* reload++
*latch* --print-config [--show-origin]++
*latch* --version

# DESCRIPTION

latch locks the Wayland session with the *ext-session-lock-v1* protocol.
It draws an opaque screen and asks PAM for the password. The compositor
keeps the session locked if latch dies.

On LXQt, set the Wayland lock command to *latch*.

# COMMANDS

*lock*
	Lock now. This is the default. If a daemon is already running, the
	command asks the daemon instead of locking twice.

*daemon*
	Listen for logind sleep and lock requests. A second daemon exits.

*settings*
	Open the settings window. It writes only the keys you change.

*status*
	Print whether the daemon thinks the session is locked.

*reload*
	Tell the daemon to read the config again. The lock state is kept.
	Exit 1 when the daemon is not running or rejects the config.

# OPTIONS

*--config* _file_
	Use this file alone, on top of the compiled defaults.

*--ready-fd* _n_
	Write one newline to this file descriptor once the screen is covered.

*--pam-service* _name_
	PAM service. The default is *latch*.

*--require-lock*
	Exit 1 when another locker already holds the session.

*--print-config*
	Print the effective configuration.

*--show-origin*
	With *--print-config*, mark each key _default_, _system_, or _user_.

*--version*
	Print the version.

# EXIT STATUS

0
	Unlocked, or another latch already holds the lock.

1
	*--require-lock* was set and this process did not become the lock,
	or the daemon is not running or rejected *status* or *reload*.

2
	Wayland protocol error.

3
	The compositor has no *ext_session_lock_manager_v1*.

4
	Bad config or command line.

5
	*WAYLAND_DISPLAY* is not set.

# FILES

_~/.config/latch/config.yaml_
	User overrides.

_/etc/xdg/latch/config.yaml_
	System fallback.

_$XDG_RUNTIME_DIR/latch/control.sock_
	Daemon socket.

# SEE ALSO

*latch*(5)
