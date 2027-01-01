latch(1) ["latch 0.0.1" "latch 0.0.1"]

# NAME

latch - lock a Wayland session

# SYNOPSIS

*latch* [lock] [options]++
*latch* daemon++
*latch* settings++
*latch* status++
*latch* reload++
*latch* --print-config [--show-origin]++
*latch* --version++
*latch* --help

# DESCRIPTION

latch locks the Wayland session with the *ext-session-lock-v1* protocol.
It draws an opaque screen and asks PAM for the password. The compositor
keeps the session locked if latch dies.

On LXQt, set the Wayland lock command to *latch*.

# COMMANDS

*lock*
	Lock now. This is the default. If a daemon is running, the command
	asks it to lock and returns once the screen is covered. If the daemon
	reports an error or does not answer, the command locks directly.
	Without a daemon it also locks directly. A direct lock returns after
	the unlock.

	*--config*, *--pam-service*, *--ready-fd* and *--require-lock* always
	lock directly, without asking the daemon.

*daemon*
	Listen for logind sleep and lock requests, start the locker, and
	start it again if it dies while the session is locked. A second
	daemon for the same user exits with status 0 and changes nothing.
	Run one graphical session per user with it.

*settings*
	Open the settings window. It writes only the keys you change.

*status*
	Print one line with the state of the daemon:

	*OK unlocked*
		The session is not locked.

	*OK starting*
		A locker is running, and the screen is not covered yet.

	*OK locked* _seconds_
		The screen has been covered for this many seconds.

	*OK recovering*
		The session is locked, and the daemon is replacing a locker
		that died or did not cover the screen.

*reload*
	Tell the daemon to read the config again. The lock state is kept. A
	config with an error is refused, and the daemon keeps the old one.

# OPTIONS

*--config* _file_
	Use this file alone, on top of the compiled defaults.

*--ready-fd* _n_
	Write one newline to this pipe once the screen is covered. _n_ is 3 or
	higher.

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

*--help*
	Print a summary of the commands and options.

# EXIT STATUS

0
	The daemon covered the screen, or a direct lock was unlocked. Also a
	direct lock that found another locker holding the session, unless
	*--require-lock* was set or the daemon had failed first.

1
	Another locker already holds the session, and that was not acceptable
	as described above. For *status* and *reload*, the daemon is not
	running. For *reload*, also when the daemon refused the config.

2
	Wayland protocol error, or the connection to the compositor was lost.
	The session can still be locked.

3
	The compositor has no *ext_session_lock_manager_v1*.

4
	Bad command line, a file given with *--config* that cannot be used, a
	missing PAM service, or a daemon that could not start.

5
	Cannot connect to the Wayland compositor.

# FILES

_~/.config/latch/config.yaml_
	User overrides.

_/etc/xdg/latch/config.yaml_
	System fallback.

_/etc/pam.d/latch_
	PAM service. The shipped file includes *common-auth* and
	*common-account*, which exist on Debian and its derivatives. Other
	systems need a file that names their own stack.

_$XDG_RUNTIME_DIR/latch/control.sock_
	Daemon socket.

_$XDG_RUNTIME_DIR/latch/locker_
	The locker that covers the screen, so that a restarted daemon can
	watch it.

_$XDG_RUNTIME_DIR/latch/validated.yaml_
	The last config that the daemon accepted. Its lockers read this file,
	so a later mistake in the config cannot stop them.

# NOTES

A rejected password counts as a failed login for PAM. With *pam_faillock*(8)
or a similar module, some wrong passwords on the lock screen lock the account
for a while, and the right password is refused too.

# SEE ALSO

*latch*(5)
