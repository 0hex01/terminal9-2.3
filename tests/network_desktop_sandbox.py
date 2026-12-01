#!/usr/bin/python3
"""Socket activation stand-in used ONLY in the private desktop test namespace."""
import os
from pathlib import Path
import socket
import subprocess
import sys
import threading

root = Path(__file__).resolve().parents[1]
mapping = Path("/proc/self/uid_map").read_text().split()
assert os.getuid() == 0 and len(mapping) == 3 and mapping[0] == "0" and int(mapping[1]) > 0
base=Path("/run/terminal9-network")
base.mkdir(mode=0o755, exist_ok=True)
with socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET) as listener:
    listener.bind(str(base/"control")); listener.listen(8)
    def accept():
        while True:
            c,_=listener.accept()
            p=subprocess.Popen([sys.executable,str(root/"network/broker.py")],stdin=c)
            c.close()
            threading.Thread(target=p.wait,daemon=True).start()
    threading.Thread(target=accept,daemon=True).start()
    for test in ("ui.py","network_ui_flow.py"):
        subprocess.run([sys.executable,str(root/"tests"/test)],check=True)
