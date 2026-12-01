# Terminal9 loads this only for interactive Bash panes.
[[ $- == *i* ]] || return
_terminal9_legacy=${HISTFILE:-$HOME/.bash_history}
HISTFILE=
if [[ -r ~/.bashrc ]]; then
    source ~/.bashrc
fi
_terminal9_history_file=${HISTFILE-}
_terminal9_history_enabled=${HISTFILE+x}
HISTFILE=/dev/null
if [[ $_terminal9_history_enabled && $_terminal9_history_file != /dev/null && -o history ]]; then
    source "${BASH_SOURCE[0]%/*}/history.bash"
    _terminal9_history_open "${_terminal9_history_file:-$_terminal9_legacy}"
fi
unset _terminal9_legacy _terminal9_history_file _terminal9_history_enabled

# Respect a line editor already initialized by the user's Bash configuration.
declare -F ble-attach >/dev/null && return

# Bundled release: https://github.com/akinomyoga/ble.sh/releases/tag/v0.4.0-devel3
_terminal9_editor="${BASH_SOURCE[0]%/*}/blesh/ble.sh"
# ble.sh uses scratch files while editing history. Never fall back to a
# disk-backed /tmp. The override is scoped to editor setup, not child commands.
_terminal9_run=${XDG_RUNTIME_DIR:-/run/user/$UID}
_terminal9_safe_run() {
    [[ -d $1 && -O $1 && ! -L $1 && -x $1 && -w $1 &&
       $(/usr/bin/stat -c %a -- "$1") == 700 &&
       $(/usr/bin/stat -f -c %T -- "$1") == tmpfs ]]
}
if ! _terminal9_safe_run "$_terminal9_run"; then
    _terminal9_run=/dev/shm/terminal9-$UID
    [[ -d $_terminal9_run ]] || /usr/bin/mkdir -m 700 -- "$_terminal9_run" 2>/dev/null
fi
if [[ -r $_terminal9_editor ]]; then
    # Use VTE's narrow ambiguous characters and the bundled editor's Unicode table.
    if _terminal9_safe_run "$_terminal9_run"; then
        XDG_RUNTIME_DIR=$_terminal9_run source "$_terminal9_editor" --attach=none --norc \
            -o char_width_mode=west -o char_width_version=15.0
    else
        printf '%s\n' 'Terminal9: no private tmpfs for editor history; using Bash readline.' >&2
    fi
fi
unset _terminal9_editor _terminal9_run
unset -f _terminal9_safe_run
declare -F ble-attach >/dev/null || return

bleopt complete_auto_complete=1 complete_auto_history=1 complete_auto_menu=0
bleopt highlight_syntax= highlight_filename= highlight_variable=
bleopt prompt_eol_mark= exec_errexit_mark= exec_elapsed_mark=
ble-face auto_complete='fg=244'

# Enter submits a complete buffer; unfinished Bash syntax gets another line.
for _terminal9_map in emacs vi_imap; do
    ble-bind -m "$_terminal9_map" -f C-m 'accept-line syntax'
    ble-bind -m "$_terminal9_map" -f RET 'accept-line syntax'
done
unset _terminal9_map
blehook/eval-after-load keymap_emacs 'bleopt keymap_emacs_mode_string_multiline='

# These completion hooks are from the bundled ble.sh release.
ble-import lib/core-complete
_ble_complete_auto_source=(history)

# ble.sh displays the suggestion as a region after the cursor. Moving the
# cursor one character narrows that region and commits the character before it.
function ble/widget/terminal9/accept-history-character {
    if [[ $_ble_complete_ac_type != h ]] || ((_ble_edit_mark != ${#_ble_edit_str})); then
        ble/widget/auto_complete/cancel-default
    elif ((_ble_edit_ind + 1 < _ble_edit_mark)); then
        ((_ble_edit_ind += 1))
    else
        ble/widget/auto_complete/insert
    fi
}

ble-bind -m auto_complete -f right terminal9/accept-history-character
for _terminal9_key in C-f C-e end M-f M-right S-RET S-C-m C-j C-RET; do
    ble-bind -m auto_complete -f "$_terminal9_key" auto_complete/cancel-default
done
unset _terminal9_key
# Only route selection keys to the PTY while ble.sh is editing a command.
blehook PRECMD+='builtin printf "\e]666;vte.ext.terminal9.editor=1\e\\\\" >&2'
blehook PREEXEC+='builtin printf "\e]666;vte.ext.terminal9.editor=0\e\\\\" >&2'
if [[ ${_terminal9_history_in-} ]]; then
    blehook PREEXEC+='_terminal9_history_sync'
fi
ble-attach
