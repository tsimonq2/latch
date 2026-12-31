#!/usr/bin/env python3
"""Stand-in for the daemon's control socket. Usage: fake_daemon.py MODE"""
import os
import socket
import sys
import time

mode = sys.argv[1]
directory = os.path.join(os.environ["XDG_RUNTIME_DIR"], "latch")
os.makedirs(directory, mode=0o700, exist_ok=True)
path = os.path.join(directory, "control.sock")
server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
server.bind(path + ".new")
server.listen(4)
# The socket appears under its real name only once it accepts connections.
os.rename(path + ".new", path)
while True:
    client, _ = server.accept()
    client.recv(256)
    if mode == "silent":
        time.sleep(30)
    elif mode == "error":
        client.sendall(b"ERR lock failed\n")
    elif mode == "truncated":
        client.sendall(b"OK")
    elif mode == "slow":
        for byte in b"OK\n":
            client.sendall(bytes([byte]))
            time.sleep(0.2)
    elif mode == "long":
        client.sendall(b"OK " + b"x" * 2000)
        time.sleep(0.2)
        client.sendall(b" end\n")
    client.close()
