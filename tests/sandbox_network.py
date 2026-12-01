"""Run only through network-isolated.sh --sandbox."""
import array
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(root/"network"))
from launch import sandbox_command

assert os.getuid()==0 and int(Path("/proc/self/uid_map").read_text().split()[1])>0
Path("/run/terminal9-network").mkdir()
ctl, peer=socket.socketpair(socket.AF_UNIX,socket.SOCK_SEQPACKET)
lease, writer=os.pipe()
broker=subprocess.Popen([sys.executable,root/"network/broker.py"],stdin=peer)
peer.close()
ctl.settimeout(8)
ctl.sendmsg([b"S"],[(socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array("i",[lease]))])
os.close(lease)
client=None
try:
    info=json.loads(ctl.recv(512))
    assert info["sandbox"]
    with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX) as ui:
        ui.bind(tmp+"/ui")
        cmd=sandbox_command(info["mode"],tmp+"/ui")
        probe=r'''
import os, socket, sys, subprocess
from pathlib import Path
assert os.getcwd()=="/work" and not Path("/home/user").exists()
assert not Path("/run/user").exists() and not Path("/run/terminal9-network").exists()
assert not any(os.getenv(k) for k in ("DISPLAY","SSH_AUTH_SOCK","DBUS_SESSION_BUS_ADDRESS"))
assert "CapEff:\t0000000000000000" in Path("/proc/self/status").read_text()
assert "NoNewPrivs:\t1" in Path("/proc/self/status").read_text()
assert subprocess.run(["unshare","-Ur","true"],stderr=subprocess.DEVNULL).returncode
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.bind(("127.0.0.1",0));s.settimeout(.4)
print("ready",flush=True)
for action in sys.stdin:
 a=action.strip()
 if a=="packet":
  try:
   s.sendto(b"ok",s.getsockname())
   result=s.recv(16).decode()
  except (PermissionError,TimeoutError): result="blocked"
 else:
  result=subprocess.check_output(["9sandbox-net",a],text=True).strip()
 print(result,flush=True)
'''
        cmd=cmd[:cmd.index("--")+1]+[sys.executable,"-c",probe]
        client=subprocess.Popen([root/"network/enter",info["pane"],*cmd],
            stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
        def read():
            assert select.select([client.stdout],[],[],6)[0]
            return client.stdout.readline().strip()
        def send(s):
            client.stdin.write(s+"\n");client.stdin.flush()
        def approve(req):
            subprocess.run([sys.executable,root/"network/approve.py",info["pane"],req[0]],
                           input=b"approve\n",check=True)
        assert read()=="ready"
        send("status");assert read()=="Sandbox network: off"
        send("packet");assert read()=="blocked"
        send("on");assert read()=="Sandbox network: pending"
        req=json.loads(ctl.recv(256));assert req[1]=="SANDBOX"
        ctl.send(req[0].encode());send("status");assert read()=="Sandbox network: off"
        send("on");assert read()=="Sandbox network: pending"
        approve(json.loads(ctl.recv(256)))
        send("status");assert read()=="Sandbox network: on"
        send("packet");approve(json.loads(ctl.recv(256)));assert read()=="ok"
        send("off");assert read()=="Sandbox network: off"
        assert json.loads(ctl.recv(256))["reset_requests"]
        send("packet");assert read()=="blocked"
        print("PASS: isolated workspace, no host agents/capabilities, default deny, authenticated enable, destination approval and live revocation")
finally:
    os.close(writer)
    if client:
        client.stdin.close();client.wait(timeout=5)
    broker.wait(timeout=6)
