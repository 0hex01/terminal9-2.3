#!/usr/bin/python3 -I
"""VTE child entry point: host-side approval UI, isolated shell as session leader."""
import json
import array
import os
import re
import signal
import socket
import struct
import subprocess
import sys

LIB = "/usr/libexec/terminal9-network"


def monitor(sock, pane):
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk
    pending = []
    active = None
    auth = None
    sock.setblocking(False)

    def deny(token):
        try:
            sock.send(token.encode("ascii"))
        except OSError:
            Gtk.main_quit()

    def show():
        nonlocal active
        if active or auth or not pending:
            return
        token, proto, host, port = pending.pop(0)
        active = Gtk.MessageDialog(message_type=Gtk.MessageType.QUESTION,
            buttons=Gtk.ButtonsType.NONE, text=("Enable networking for this sandbox?"
                if proto == "SANDBOX" else "Allow this network destination?"))
        active.set_title("Terminal9 network approval")
        active.format_secondary_text(
            f"{proto}  {host}" + (f"  port {port}" if port is not None else "") +
            f"\n\nApproval requires fresh sudo authentication and lasts only for {pane}.")
        active.add_buttons("Decline", Gtk.ResponseType.CANCEL, "Approve…", Gtk.ResponseType.OK)
        active.set_default_response(Gtk.ResponseType.CANCEL)
        def esc(dialog, event):
            if event.keyval == Gdk.KEY_Escape:
                dialog.response(Gtk.ResponseType.CANCEL)
                return True
            return False
        active.connect("key-press-event", esc)

        def response(dlg, result):
            nonlocal active, auth
            dlg.destroy()
            active = None
            if result != Gtk.ResponseType.OK:
                deny(token)
                show()
                return
            cmd = [f"{LIB}/approve", pane, token]
            env = dict(os.environ, SUDO_ASKPASS=f"{LIB}/askpass")
            try:
                probe = subprocess.run(["/usr/bin/sudo", "-kn", "--", *cmd], env=env,
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    timeout=3)
                if probe.returncode == 0:
                    raise ValueError("sudo does not require a password; refusing approval")
                auth = subprocess.Popen(["/usr/bin/sudo", "-A", "-k", "-p",
                    f"Terminal9: approve {proto} {host}" + (f" port {port}" if port is not None else "")
                    + f" for {pane} (sudo password): ",
                    "--", *cmd], env=env, stdin=subprocess.PIPE, start_new_session=True)
                auth.stdin.write(b"approve\n")
                auth.stdin.close()
            except (OSError, ValueError, subprocess.TimeoutExpired) as e:
                print(f"Terminal9 network: {e}", file=sys.stderr)
                deny(token)
                show()
                return
            def finished():
                nonlocal auth
                if auth.poll() is None:
                    return True
                if auth.returncode:
                    deny(token)
                auth = None
                show()
                return False
            GLib.timeout_add(100, finished)
        active.connect("response", response)
        active.show_all()

    def receive(_fd, condition):
        if condition & (GLib.IO_HUP | GLib.IO_ERR):
            Gtk.main_quit()
            return False
        data = sock.recv(1024)
        if not data:
            Gtk.main_quit()
            return False
        req = json.loads(data)
        if isinstance(req, dict) and req.get("reset_requests"):
            pending.clear()
            if active:
                active.response(Gtk.ResponseType.CANCEL)
            if auth is not None and auth.poll() is None:
                try:
                    os.killpg(auth.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            return True
        if len(pending) >= 16:
            deny(req[0])
        else:
            pending.append(req)
            show()
        return True

    def pane_closed(*_):
        sock.close()
        Gtk.main_quit()
        return False
    GLib.io_add_watch(3, GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, pane_closed)
    GLib.io_add_watch(sock.fileno(), GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, receive)
    try:
        Gtk.main()
    finally:
        if auth is not None and auth.poll() is None:
            try:
                os.killpg(auth.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass


def run():
    os.fstat(3)  # read end of the GUI-owned lease
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    sock.settimeout(10)
    sock.connect("/run/terminal9-network/control")
    _, uid, _ = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    if uid != 0:
        raise RuntimeError("untrusted network service")
    sandbox = sys.argv[1:2] == ["--sandbox"]
    sock.sendmsg([b"S" if sandbox else b"L"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [3]))])
    reply = json.loads(sock.recv(512))
    pane = reply["pane"]
    if sandbox and reply.get("sandbox") is not True:
        raise RuntimeError("sandbox is not supported by the installed broker")
    if not re.fullmatch(r"pane-[a-z0-9_]{8}", pane):
        raise RuntimeError("invalid pane identifier")
    if not os.fork():
        try:
            monitor(sock, pane)
        finally:
            os._exit(0)
    sock.close()
    os.close(3)
    print(f"Terminal9 network approval: {pane}", file=sys.stderr)
    args = sys.argv[1:]
    if sandbox:
        mode = reply["mode"]
        if not re.fullmatch(r"/run/terminal9-network/mode-[0-9]+", mode):
            raise RuntimeError("invalid sandbox control path")
        args = sandbox_command(mode, os.environ["TERMINAL9_PANE_SOCKET"])
    os.execv(f"{LIB}/enter", ["terminal9-network-enter", pane, *args])


def sandbox_command(mode, ui):
    # No host home, runtime directory, session bus, agents, display or rc files.
    # Mount only this pane's two control endpoints. Never invoke a host shell.
    args = ["/usr/bin/bwrap", "--unshare-user", "--disable-userns", "--unshare-pid",
            "--unshare-uts", "--unshare-ipc", "--unshare-cgroup-try", "--die-with-parent",
            "--new-session", "--cap-drop", "ALL", "--clearenv", "--ro-bind", "/usr", "/usr",
            "--proc", "/proc", "--dev", "/dev", "--size", "67108864", "--tmpfs", "/tmp",
            "--size", "67108864", "--tmpfs", "/work",
            "--dir", "/etc", "--ro-bind", "/etc/resolv.conf", "/etc/resolv.conf",
            "--ro-bind", "/etc/ssl/certs", "/etc/ssl/certs", "--dir", "/run",
            "--ro-bind", mode, "/run/net", "--ro-bind", ui, "/run/ui"]
    for link in ("bin", "sbin", "lib", "lib64"):
        if os.path.exists("/"+link):
            args.extend(["--ro-bind", "/"+link, "/"+link])
    args.extend(["--dir", "/commands"])
    for name in ("9private", "9clear", "9sandbox-net"):
        args.extend(["--ro-bind", LIB+"/pane-command", "/commands/"+name])
    args.extend(["--setenv", "HOME", "/work", "--setenv", "PATH", "/commands:/bin:/usr/bin",
                 "--setenv", "TERM", "xterm-256color", "--setenv", "HISTFILE", "/dev/null",
                 "--setenv", "PS1", "sandbox:\\w\\$ ", "--setenv", "TERMINAL9_PANE_SOCKET", "/run/ui",
                 "--remount-ro", "/", "--chdir", "/work", "--",
                 "/usr/bin/script", "-qefc", "exec /bin/bash --noprofile --norc -i", "/dev/null"])
    return args


if __name__ == "__main__":
    try:
        run()
    except Exception as e:
        print(f"Terminal9: protected pane unavailable ({e}). No shell was started.", file=sys.stderr)
        if sys.stdin.isatty():
            input("Install or repair the Terminal9 network broker. Press Enter to close.")
        sys.exit(1)
