#!/usr/bin/python3
"""Interact with the actual askpass dialog using only a synthetic test value."""
from pathlib import Path
import subprocess
import time
root = Path(__file__).resolve().parents[1]
for key, expected, code in [("Escape", b"", 1), ("Return", b"synthetic-test-value\n", 0)]:
    proc = subprocess.Popen(["/usr/bin/python3", "-I", str(root/"network/askpass.py"),
                             "Synthetic test prompt"], stdout=subprocess.PIPE)
    try:
        window = subprocess.check_output(["timeout","5","xdotool","search","--sync","--all",
            "--onlyvisible","--pid",str(proc.pid),"--name","^Terminal9 network authentication$"],
            text=True).splitlines()[0]
        subprocess.run(["xdotool","windowactivate","--sync",window], check=True)
        subprocess.run(["xdotool","type","--clearmodifiers","synthetic-test-value"],check=True)
        subprocess.run(["xdotool","key","--clearmodifiers",key],check=True)
        out,_ = proc.communicate(timeout=3)
        assert (out,proc.returncode) == (expected,code)
    finally:
        if proc.poll() is None: proc.kill()
print("PASS: network password dialog discards partial entry on Esc; Return submits synthetic input")
