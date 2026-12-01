#!/usr/bin/python3
"""Exercise the history vault and bundled Bash editor without using a real sudo credential."""
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

import pexpect
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "terminal9"
HELPER = ROOT / "network/history-helper"


def wait(test):
    until = time.monotonic() + 8
    while time.monotonic() < until:
        if test():
            return
        time.sleep(.03)
    assert test(), "timed out waiting for history operation"


def helper_env(base):
    policy = base / "policy"
    policy.mkdir(parents=True, exist_ok=True)
    manifest = base / "manifest.sha256"
    digest = hashlib.sha256(HELPER.read_bytes()).hexdigest()
    manifest.write_text(f"{digest}  history-helper\n", encoding="utf-8")
    os.chmod(manifest, 0o644)
    return {
        "TERMINAL9_SIGNED_POLICY_DIR": str(policy),
        "TERMINAL9_SIGNED_MANIFEST": str(manifest),
    }


def read_meta(uid=0):
    meta = Path(f"/var/lib/terminal9/history-keys/{uid}.meta")
    key_id, created = meta.read_text(encoding="ascii").strip().split()
    return key_id, int(created)


def decrypt_vault_blob(blob, uid=0):
    current = Path(f"/var/lib/terminal9/history-keys/{uid}")
    if blob.startswith(b"T9H2"):
        key_id = blob[4:8].hex()
        nonce, payload = blob[8:20], blob[20:]
        active_id, _ = read_meta(uid)
        keypath = current if key_id == active_id else current.with_name(f"{uid}.key.{key_id}")
        key = keypath.read_bytes()
        return AESGCM(key).decrypt(nonce, payload, b"T9H2" + blob[4:8])
    if blob.startswith(b"T9H1"):
        nonce, payload = blob[4:16], blob[16:]
        return AESGCM(current.read_bytes()).decrypt(nonce, payload, b"T9H1")
    raise AssertionError("unknown vault format")


def vault_tests(home):
    env = dict(os.environ, XDG_STATE_HOME=str(home), TERMINAL9_HISTORY_ROTATE_SECONDS="315360000")
    env.update(helper_env(home))
    keypath = Path("/var/lib/terminal9/history-keys/0")
    keypath.parent.mkdir(parents=True, mode=0o700, exist_ok=True)

    def session(*entries, extra_env=None):
        env_now = dict(env)
        if extra_env:
            env_now.update(extra_env)
        p = subprocess.Popen([str(BIN), "--history-session"], env=env_now,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        token = p.stdout.readline()
        helper = subprocess.run([HELPER], env=dict(env_now, SUDO_UID="0"), input=token, check=False)
        payload = b"!" + b"".join(e + b"\0" for e in entries) if helper.returncode == 0 else b""
        out, err = p.communicate(payload, timeout=8)
        return subprocess.CompletedProcess(p.args, p.returncode, out, err)

    a, b = b"private first command", b"multiline\nentry"
    assert session(a, b).returncode == 0
    path = home / "terminal9/history.enc"
    data = path.read_bytes()
    assert a not in data and b not in data and data[:4] == b"T9H2"
    assert decrypt_vault_blob(data) == a + b"\0" + b + b"\0"
    assert session().stdout == a + b"\0" + b + b"\0\0"
    others = [f"pane {i}".encode() for i in range(10)]
    with ThreadPoolExecutor(max_workers=5) as pool:
        assert all(r.returncode == 0 for r in pool.map(lambda e: session(e), others))
    assert sorted(session().stdout.split(b"\0")[:-2]) == sorted([a, b, *others])

    # Secret-like commands execute but do not persist to encrypted history.
    secret = b"export API_TOKEN=abcdEFGH12345678"
    assert session(secret).returncode == 0
    persisted = session().stdout
    assert secret not in persisted and a in persisted

    before = path.read_bytes()
    old_id, _ = read_meta()
    Path("/var/lib/terminal9/history-keys/0.meta").write_text(f"{old_id} 1\n", encoding="ascii")
    rotated = session(b"after-rotate", extra_env={"TERMINAL9_HISTORY_ROTATE_SECONDS": "1"})
    assert rotated.returncode == 0
    new_id, _ = read_meta()
    assert new_id != old_id
    assert Path(f"/var/lib/terminal9/history-keys/0.key.{old_id}").exists()
    rotated_blob = path.read_bytes()
    assert rotated_blob[:4] == b"T9H2" and rotated_blob[4:8].hex() == new_id
    assert b"after-rotate\0" in decrypt_vault_blob(rotated_blob)
    assert before != rotated_blob

    # Enforcement blocks tampered or unsigned helpers unless explicitly disabled.
    manifest = Path(env["TERMINAL9_SIGNED_MANIFEST"])
    manifest.write_text("0" * 64 + "  history-helper\n", encoding="ascii")
    os.chmod(manifest, 0o644)
    blocked = session(b"blocked-by-signing")
    assert blocked.returncode != 0
    marker = Path(env["TERMINAL9_SIGNED_POLICY_DIR"]) / "unsigned-enforcement.disabled"
    marker.write_text("disabled for test\n", encoding="utf-8")
    assert session(b"allowed-when-disabled").returncode == 0
    marker.unlink()
    env.update(helper_env(home))

    data = path.read_bytes()
    keypath.write_bytes(os.urandom(32))
    assert session(b"new").returncode != 0 and path.read_bytes() == data
    path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    bad = path.read_bytes()
    r = session(b"new")
    assert r.returncode != 0 and not r.stdout and path.read_bytes() == bad
    print("PASS: key rotation, signed-helper enforcement toggle, tamper checks, and secret filtering work")


def editor_tests(home):
    shell = home / "shell"
    shell.mkdir()
    (shell / "blesh").symlink_to(ROOT / "shell/blesh")
    (shell / "terminal9.bashrc").write_bytes((ROOT / "shell/terminal9.bashrc").read_bytes())
    signed = helper_env(home)
    # Only the temporary test copy replaces sudo. The production binary and rc
    # provide no environment override for the credential provider.
    sudo = home / "test-sudo"
    sudo.write_text('''#!/bin/sh
if [ "$1" = -kn ]; then [ -f "$HOME/passwordless" ]; exit $?; fi
if [ "$1" = -K ]; then exit 0; fi
printf 'auth\\n' >> "$HOME/auth.calls"
if [ -e "$HOME/wait-for-esc" ]; then
    printf '%s' "$3" >/dev/tty
    IFS= read -r unused </dev/tty || exit 1
    exit 1
fi
if [ -e "$HOME/denied" ]; then exit 1; fi
exec env SUDO_UID=0 "$5"
''')
    sudo.chmod(0o700)
    (shell / "history.bash").write_text((ROOT / "shell/history.bash").read_text()
                                       .replace("/usr/bin/sudo", shlex.quote(str(sudo)))
                                       .replace("/usr/libexec/terminal9-network/history-helper", str(HELPER)))
    (home / ".bashrc").write_text("PS1='T9> '\nHISTCONTROL=ignorespace\n")
    legacy = b"printf legacy-ok > old.result\n"
    (home / ".bash_history").write_bytes(legacy)
    env = dict(os.environ, HOME=str(home), TERM="xterm-256color", TERMINAL9_HISTORY_BIN=str(BIN),
               XDG_STATE_HOME=str(home/"state"), XDG_CACHE_HOME=str(home/"cache"),
               XDG_CONFIG_HOME=str(home/"config"), **signed)
    env.pop("HISTFILE", None)

    def launch():
        child = pexpect.spawn("/bin/bash", ["--rcfile", str(shell/"terminal9.bashrc"), "-i"],
                              env=env, cwd=home, timeout=8)
        child.expect_exact(b"T9> ")
        time.sleep(.3)
        return child

    child = launch()
    try:
        child.send(b"\x1b[A\r")
        wait(lambda: (home/"old.result").exists())
        child.sendline(b"printf encrypted-marker >> recalled.result")
        wait(lambda: (home/"recalled.result").exists())
        child.sendline(b"export API_TOKEN=ABCD1234EFGH5678")
        child.expect_exact(b"was not saved to encrypted history")
        time.sleep(.3)
    finally:
        child.close(force=True)
    vault = home/"state/terminal9/history.enc"
    wait(vault.exists)
    assert b"encrypted-marker" not in vault.read_bytes()

    child = launch()
    try:
        child.sendline(b" builtin history > persisted.result")
        wait(lambda: (home/"persisted.result").exists())
        persisted = (home/"persisted.result").read_bytes()
        assert b"encrypted-marker" in persisted and b"API_TOKEN=ABCD1234EFGH5678" not in persisted
        child.send(b"\x1b[A\r")
        wait(lambda: (home/"recalled.result").read_bytes() == b"encrypted-marker"*2)
        # Accept only the next suggested character ('r') with Right Arrow.
        child.send(b"printf encrypted-marker >> ")
        time.sleep(.4)
        child.send(b"\x1b[C")
        child.sendline(b"est.result")
        wait(lambda: (home/"rest.result").exists())
    finally:
        child.close(force=True)

    before = vault.read_bytes()
    (home/"denied").touch()
    child = launch()
    try:
        child.sendline(b" builtin history > denied.result")
        wait(lambda: (home/"denied.result").exists())
        denied = (home/"denied.result").read_bytes()
        assert b"legacy-ok" not in denied and b"encrypted-marker" not in denied
    finally:
        child.close(force=True)
    assert vault.read_bytes() == before and (home/".bash_history").read_bytes() == legacy
    assert (home/"auth.calls").read_bytes().count(b"auth\n") == 3
    (home/"passwordless").touch()
    child = launch()
    try:
        child.sendline(b" builtin history > passwordless.result")
        wait(lambda: (home/"passwordless.result").exists())
        text = (home/"passwordless.result").read_bytes()
        assert b"legacy-ok" not in text and b"encrypted-marker" not in text
    finally:
        child.close(force=True)
    assert (home/"auth.calls").read_bytes().count(b"auth\n") == 3
    assert vault.read_bytes() == before
    (home/"passwordless").unlink()
    (home/"wait-for-esc").touch()
    child = pexpect.spawn("/bin/bash", ["--rcfile", str(shell/"terminal9.bashrc"), "-i"],
                          env=env, cwd=home, timeout=8)
    try:
        child.expect_exact(b"press Esc to cancel; sudo password")
        child.send(b"\x1b")
        child.expect_exact(b"T9> ")
        time.sleep(.3)
        child.sendline(b" builtin history > esc.result; stty -a > tty.result")
        wait(lambda: (home/"tty.result").exists() and (home/"tty.result").stat().st_size)
        assert b"legacy-ok" not in (home/"esc.result").read_bytes()
        assert b"encrypted-marker" not in (home/"esc.result").read_bytes()
        assert b"intr = ^C;" in (home/"tty.result").read_bytes()
    finally:
        child.close(force=True)
    assert vault.read_bytes() == before
    print("PASS: pressing Esc cancels without Enter and restores the tty interrupt key")
    print("PASS: authentication requested per session; legacy recall, restart recall, one-character "
          "history completion, secret redaction, and denied-session isolation")


def signed_toggle_tests(home):
    env = dict(os.environ, TERMINAL9_SIGNED_POLICY_DIR=str(home / "policy"))
    marker = Path(env["TERMINAL9_SIGNED_POLICY_DIR"]) / "unsigned-enforcement.disabled"
    subprocess.run([ROOT / "shell/9signed-off"], env=env, check=True)
    assert marker.exists()
    subprocess.run([ROOT / "shell/9signed-status"], env=env, check=True, capture_output=True)
    assert subprocess.check_output([ROOT / "shell/9signed-status"], env=env).strip() == b"disabled"
    subprocess.run([ROOT / "shell/9signed-on"], env=env, check=True)
    assert not marker.exists()
    assert subprocess.check_output([ROOT / "shell/9signed-status"], env=env).strip() == b"enabled"
    print("PASS: signed-artifact enforcement enable/disable commands toggle state")


if __name__ == "__main__":
    if "--isolated" not in sys.argv:
        os.execvp("unshare", ["unshare", "-Urnm", "--", sys.executable, __file__, "--isolated"])
    assert os.getuid() == 0 and int(Path("/proc/self/uid_map").read_text().split()[1]) > 0
    subprocess.run(["mount", "-t", "tmpfs", "tmpfs", "/var/lib"], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        vault_tests(root / "vault")
        signed_toggle_tests(root / "signed")
        (root / "editor").mkdir()
        editor_tests(root / "editor")
