#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Simon Quigley

"""Private-bus login1 stand-in for sleep-inhibitor tests."""

import os
import sys
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)

inhibitor_read = None
inhibitor_write = None


class Login1(dbus.service.Object):
    def __init__(self, bus):
        name = dbus.service.BusName("org.freedesktop.login1", bus)
        super().__init__(bus, "/org/freedesktop/login1", bus_name=name)

    @dbus.service.method("org.freedesktop.login1.Manager", in_signature="ssss", out_signature="h")
    def Inhibit(self, what, who, why, mode):
        global inhibitor_read, inhibitor_write
        inhibitor_read, inhibitor_write = os.pipe()
        path = os.environ["LATCH_INHIBIT_FD_FILE"]
        with open(path, "w", encoding="utf-8") as out:
            out.write(str(inhibitor_read))
        return dbus.types.UnixFd(inhibitor_write)

    @dbus.service.method("org.freedesktop.login1.Manager", in_signature="s", out_signature="o")
    def GetSession(self, session_id):
        raise dbus.exceptions.DBusException("no session", name="org.freedesktop.login1.NoSession")

    @dbus.service.method("org.freedesktop.login1.Manager", in_signature="u", out_signature="o")
    def GetSessionByPID(self, pid):
        raise dbus.exceptions.DBusException("no session", name="org.freedesktop.login1.NoSession")

    @dbus.service.signal("org.freedesktop.login1.Manager", signature="b")
    def PrepareForSleep(self, starting):
        pass


class Session(dbus.service.Object):
    def __init__(self, bus, path):
        super().__init__(bus, path)

    @dbus.service.signal("org.freedesktop.login1.Session", signature="")
    def Unlock(self):
        pass

    @dbus.service.method("org.freedesktop.login1.Session", in_signature="b", out_signature="")
    def SetLockedHint(self, locked):
        path = os.environ.get("LATCH_HINT_FILE")
        if path:
            with open(path, "a", encoding="utf-8") as out:
                out.write("1\n" if locked else "0\n")
        delay = float(os.environ.get("LATCH_HINT_DELAY", "0"))
        if delay > 0:
            time.sleep(delay)


class User(dbus.service.Object):
    def __init__(self, bus):
        super().__init__(bus, "/org/freedesktop/login1/user/self")

    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        if interface == "org.freedesktop.login1.User" and name == "Display":
            path = os.environ.get("LATCH_DISPLAY_PATH", "/")
            path_file = os.environ.get("LATCH_DISPLAY_PATH_FILE")
            if path_file and os.path.exists(path_file):
                with open(path_file, encoding="utf-8") as src:
                    path = src.read().strip() or path
            return dbus.Struct((dbus.String("seat0"), dbus.ObjectPath(path)), signature="so")
        raise dbus.exceptions.DBusException("unknown property")


def main():
    bus = dbus.SystemBus()
    login = Login1(bus)
    user = User(bus)
    session = Session(bus, "/org/freedesktop/login1/session/_1")
    loop = GLib.MainLoop()

    def maybe_sleep():
        trigger = os.environ.get("LATCH_SLEEP_TRIGGER")
        if trigger and os.path.exists(trigger):
            login.PrepareForSleep(True)
            return False
        return True

    def maybe_unlock():
        trigger = os.environ.get("LATCH_UNLOCK_TRIGGER")
        if trigger and os.path.exists(trigger):
            os.unlink(trigger)
            session.Unlock()
        return True

    GLib.timeout_add(50, maybe_sleep)
    GLib.timeout_add(50, maybe_unlock)
    loop.run()


if __name__ == "__main__":
    sys.exit(main())
