#!/usr/bin/python3 -I
import os
import re
import socket
import sys

if (os.geteuid() != 0 or len(sys.argv) != 3 or
    not re.fullmatch(r"pane-[a-z0-9_]{8}", sys.argv[1]) or
    not re.fullmatch(r"[a-f0-9]{48}", sys.argv[2])):
    sys.exit(1)
# The NOPASSWD check runs the identical sudo command with empty stdin.
if sys.stdin.buffer.read(9) != b"approve\n":
    sys.exit(0)
with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sock:
    sock.settimeout(3)
    sock.connect(f"/run/terminal9-network/{sys.argv[1]}/approve")
    sock.send(sys.argv[2].encode("ascii"))
    sys.exit(0 if sock.recv(16) == b"ok" else 1)
