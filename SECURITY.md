# Terminal input and output

For pane-scoped network approvals, sudo password cancellation, and manual
broker installation, see [NETWORK.md](NETWORK.md).

Terminal9 rejects the entire paste if clipboard text contains an escape character,
another C0/C1 control (except tab or newline), or a bidirectional formatting
control. It does not silently rewrite a command. Single-line pastes, including
tabs, do not prompt. Multiline pastes require confirmation by default. Run
`9paste off` to skip the prompt across instances, `9paste on` to restore it,
or `9paste status` to check. The hidden-control block always applies to the Paste
menu, paste shortcuts and middle-button primary-selection paste. Local file
drops are shell-quoted; paths containing tabs, line breaks or rejected
controls are skipped.

Shell output still goes through VTE so colors, cursor movement and full-screen
programs work. Terminal9 does not use program-supplied titles for pane or tab
labels, and disables VTE hyperlinks and SIXEL graphics.

These controls do not make ordinary shell commands safe, guarantee that screen
contents are truthful, or sandbox a running program. Review commands before
pressing Enter. Depending on the foreground program, an approved multiline
paste may execute immediately.

## Bash history

Each interactive Terminal9 Bash pane requests fresh sudo authentication before
reading saved history or recording new commands. Press Esc at the password
prompt (no Enter needed) for a memory-only
session. A passwordless sudo rule is not accepted. `HISTFILE=/dev/null` in your
`.bashrc` disables persistence and the unlock prompt.

After authentication, Up Arrow and the bundled editor's history suggestions
work in the usual way. Existing Bash history is read **as your user**, not as
root. Terminal9 leaves its original file and permissions untouched; other Bash
sessions and applications can still read it if its permissions allow. A custom
shell or user startup script that manages its own history is outside this policy.

Terminal9 writes new commands to `$XDG_STATE_HOME/terminal9/history.enc`
(`~/.local/state/terminal9/history.enc` by default) using AES-256-GCM. Each save
uses a new nonce and an atomic replacement under a lock shared by panes. The
vault keeps up to 16 MiB of recent history. It never falls back to a plaintext
history file. The shell-side process opens the vault files as your user. Only
the installed root-owned `history-helper` performs encryption and decryption.

Sudo provisions and reads a private 32-byte key at
`/var/lib/terminal9/history-keys/<numeric UID>`. Terminal9 rotates this key
every 90 days by default, preserves the most recent retired keys for decrypting
older vaults, and re-encrypts active history with the current key on the next
save. Back up this root-only directory securely if the history must be
recoverable. The helper retains keys in memory only for the unlocked session and
accepts bounded cryptographic requests over a private socket for the unlocked
session. Both ends verify the peer user ID. No user process receives the key,
and the root worker never opens a caller-specified vault file. Existing keys
and vaults are compatible. The shell necessarily holds recalled commands after
unlocking. This is encryption at rest, not protection against a compromised
running session, command logging, unencrypted swap, or hibernation images.

To reduce accidental leaks, Terminal9 does not persist commands that look like
secrets (for example API tokens, password assignments, bearer auth headers,
private key blocks, and common secret-related CLI flags). The command still runs
in the current shell, but Terminal9 prints a warning and skips saving that entry
to encrypted history.

Signed-artifact enforcement is enabled by default. Before unlocking history, the
root helper checks its own hash against
`/usr/libexec/terminal9-network/manifest.sha256` and refuses to run on mismatch.
`9signed-on` enforces this policy; `9signed-off` disables it after explicit sudo
authentication. Disabling enforcement allows modified privileged helpers to run
and should be used only for short-lived emergency recovery.

## Private output

`9private on` disables scrollback in this pane and marks its header **private**.
VTE cannot reduce scrollback to zero while retaining its old lines. If the
pane already has scrollback, Terminal9 asks before discarding it. The visible
screen remains. `9private off` resumes normal buffering; `9private status`
reports the setting. `9clear` clears the visible screen and scrollback. Both
actions are also in the context menu. Clear before turning privacy off if
sensitive text is still visible. This does not erase Bash history, copied text,
application logs or screenshots, and is not a secure memory wipe.

## Sandboxed pane

Run `9sandbox` and confirm to replace this pane, not the entire window.
The old shell and its screen are closed; existing detached processes are not
retroactively sandboxed. The new shell has an empty temporary `/work` home,
private process and mount namespaces, no host home, display, session bus or
SSH agent, and no inherited desktop environment. `/work` and `/tmp` are
discarded when the sandbox ends. Run `exit` to close the pane.

Networking starts **off**, including loopback. `9sandbox-net on` requests
fresh authentication in a host-side dialog; a sandbox program cannot approve
its own request. Once enabled, destinations still need normal per-pane
approval. `9sandbox-net off` blocks traffic immediately, including existing
connections, and clears old grants. `9sandbox-net status` reports `off`,
`pending` or `on`. With no host default route at startup, the sandbox works
offline; reopen it when an uplink exists to request access.

This is process and filesystem isolation, not a virtual machine or a CPU
or process-count quota. It shares the host kernel. Do not type host credentials
into the sandbox shell or paste files or secrets you intend to keep outside it.
