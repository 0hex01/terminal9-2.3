#!/usr/bin/python3
"""Synthetic sudo for the disposable desktop test mount namespace ONLY."""
import os
from pathlib import Path
import subprocess
import sys

mapping = Path("/proc/self/uid_map").read_text().split()
assert os.getuid() == 0 and len(mapping)==3 and int(mapping[1])>0
if sys.argv[1] == "-kn":
    sys.exit(1)
args=sys.argv[sys.argv.index("--")+1:]
assert args[0] == "/usr/libexec/terminal9-network/approve"
reply = subprocess.run([os.environ["SUDO_ASKPASS"], sys.argv[sys.argv.index("-p")+1]],
                       capture_output=True)
if reply.returncode or reply.stdout != b"fixture-only\n":
    sys.exit(1)
os.execv(args[0], args)
