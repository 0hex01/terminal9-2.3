#!/usr/bin/python3
"""Live VTE -> child -> packet queue -> approval -> askpass -> root verifier."""
import os
import select
import signal
import socket
import subprocess
import tempfile
from pathlib import Path
from ui import ROOT, windows, xd, wait, keys, type_text, settle, Gdk, GdkX11

mapping = Path("/proc/self/uid_map").read_text().split()
assert os.getuid() == 0 and len(mapping)==3 and int(mapping[1])>0

with tempfile.TemporaryDirectory() as t:
    home=Path(t)
    (home/".bashrc").write_text("PS1='T9> '\nHISTFILE=/dev/null\nPROMPT_COMMAND=': > \"$HOME/ready\"'\n")
    (home/"probe.py").write_text("import socket,sys\ns=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)\n"
        "s.sendto(b'fixture',('192.0.2.1',int(sys.argv[1])))\n")
    old=windows()
    env=dict(os.environ, HOME=t, XDG_CONFIG_HOME=t, SHELL="/bin/bash", TERM="xterm-256color")
    subprocess.run([str(ROOT/"terminal9")],env=env,check=True)
    wid=wait(lambda:next(iter(windows()-old),None),"no test terminal")
    pid=int(xd("getwindowpid",wid));assert Path(f"/proc/{pid}/exe").resolve()==ROOT/"terminal9"
    def find(title):
        for w in xd("search","--onlyvisible","--name","^"+title+"$",check=False).split():
            p=xd("getwindowpid",w,check=False)
            try:
                if f"HOME={t}".encode() in Path(f"/proc/{p}/environ").read_bytes().split(b"\0"):
                    return w
            except OSError:
                pass
    def dialog(title):
        w=wait(lambda:find(title),"missing "+title)
        xd("windowactivate","--sync",w)
        return w
    def approve_button(w):
        win=GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(),int(w))
        xd("mousemove","--window",w,win.get_width()*3//4,win.get_height()-20)
        xd("click",1)
    def send(port):
        xd("windowactivate","--sync",wid)
        type_text(f'/usr/bin/python3 "$HOME/probe.py" {port}');keys("Return")
    servers=[]
    try:
        wait(lambda:(home/"ready").exists(),"shell failed to initialize")
        for action in ("decline","cancel","allow"):
            s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);servers.append(s)
            s.bind(("192.0.2.1",0));port=s.getsockname()[1];send(port)
            w=dialog("Terminal9 network approval")
            assert not select.select([s],[],[],0)[0]
            if action=="decline":
                keys("Escape")
            else:
                approve_button(w);dialog("Terminal9 network authentication")
                assert not select.select([s],[],[],0)[0]
                type_text("fixture-only")
                keys("Return" if action=="allow" else "Escape")
            if action!="allow":
                assert not select.select([s],[],[],.4)[0]
            else:
                s.settimeout(4);assert s.recv(16)==b"fixture"
                send(port);assert s.recv(16)==b"fixture" and not find("Terminal9 network approval")
                keys("ctrl+shift+o");settle();send(port)
                dialog("Terminal9 network approval");keys("Escape")
                assert not select.select([s],[],[],.4)[0]
        print("PASS: actual child UDP denied before consent, Escape at both dialogs, "
              "authenticated release, same-pane reuse and independent second pane")
    finally:
        os.kill(pid,signal.SIGTERM)
        for s in servers: s.close()
