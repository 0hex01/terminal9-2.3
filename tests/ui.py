#!/usr/bin/python3
"""Desktop regressions. Requires an X11 display, xdotool, and PyGObject."""
import argparse
import json
import os
import signal
from pathlib import Path
import shlex
import subprocess
import tempfile
import time

import gi

gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
gi.require_version("GdkX11", "3.0")
gi.require_version("Vte", "2.91")
from gi.repository import Gdk, GdkX11, Gtk, Pango, Vte

ROOT = Path(__file__).resolve().parent.parent
ARTIFACTS = ROOT / "tests" / "artifacts"


def pump():
    while Gtk.events_pending():
        Gtk.main_iteration()


def wait(predicate, message, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        pump()
        result = predicate()
        if result:
            return result
        time.sleep(0.01)
    raise AssertionError(message)


def settle():
    until = time.monotonic() + 0.15
    while time.monotonic() < until:
        pump()
        time.sleep(0.01)


def xd(*args, check=True):
    proc = subprocess.Popen(
        ["xdotool", *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True,
    )
    wait(lambda: proc.poll() is not None, "xdotool timed out")
    out, err = proc.communicate()
    if check and proc.returncode:
        raise AssertionError(err)
    return out.strip()


def windows():
    return set(xd("search", "--onlyvisible", "--name", "^terminal9$", check=False).split())


def keys(*values):
    xd("key", "--clearmodifiers", *values)
    settle()


def type_text(text):
    xd("type", "--clearmodifiers", "--delay", 2, text)
    settle()


def capture(wid, name):
    win = GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(), int(wid))
    pix = Gdk.pixbuf_get_from_window(win, 0, 0, win.get_width(), win.get_height())
    assert pix, "could not capture terminal window"
    ARTIFACTS.mkdir(exist_ok=True)
    pix.savev(str(ARTIFACTS / name), "png", [], [])
    return pix


def pixel(pix, x, y):
    i = y * pix.get_rowstride() + x * pix.get_n_channels()
    return tuple(pix.get_pixels()[i:i + 3])


def terminal_origin(wid):
    pix = capture(wid, "before-selection.png")
    # The empty terminal background starts below the title, menu, and pane header.
    # Scan from inside the pane; the compositor may also draw a black outer shadow.
    cx, cy = pix.get_width() // 2, pix.get_height() // 2
    top = 1 + next(y for y in range(cy, 0, -1) if pixel(pix, cx, y) != (0, 0, 0))
    left = 1 + next(x for x in range(cx, 0, -1) if pixel(pix, x, cy) != (0, 0, 0))
    win = GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(), int(wid))
    return *win.get_origin()[1:], left, top


class FileSource:
    def __init__(self):
        self.uris = []
        self.finished = False
        self.failed = False
        self.window = Gtk.Window(title="Terminal9 regression file source")
        self.window.set_default_size(240, 90)
        self.window.move(20, 750)
        button = Gtk.Button(label="Drag test files")
        self.window.add(button)
        button.drag_source_set(
            Gdk.ModifierType.BUTTON1_MASK,
            [Gtk.TargetEntry.new("text/uri-list", 0, 0)], Gdk.DragAction.COPY,
        )
        button.connect("drag-data-get", self.data_get)
        button.connect("drag-end", self.drag_end)
        button.connect("drag-failed", self.drag_failed)
        self.window.show_all()
        settle()

    def data_get(self, _widget, _context, data, _info, _time):
        data.set_uris(self.uris)

    def drag_end(self, *_args):
        self.finished = True

    def drag_failed(self, *_args):
        self.failed = True
        return False

    def drop(self, paths, x, y):
        self.uris = [path.as_uri() for path in paths]
        self.finished = self.failed = False
        self.window.present()
        settle()
        sx, sy = self.window.get_window().get_origin()[1:]
        xd("mousemove", "--sync", sx + 100, sy + 45)
        xd("mousedown", 1)
        try:
            xd("mousemove", "--sync", sx + 115, sy + 45)
            settle()
            xd("mousemove", "--sync", x, y)
            settle()
        finally:
            xd("mouseup", 1)
        wait(lambda: self.finished, "file drag never completed")
        assert not self.failed, "file drop was rejected"
        settle()


def run(binary, selection_only, rollup_only=False, paste_only=False):
    old = windows()
    previous = xd("getactivewindow", check=False)
    wid = None
    process = None
    source = None
    with tempfile.TemporaryDirectory(prefix="terminal9-ui-") as directory:
        home = Path(directory)
        (home / ".bashrc").write_text(
            "PS1='T9> '\nHISTFILE=/dev/null\n"
            "PROMPT_COMMAND=': > \"$HOME/ready\"'\n", encoding="utf-8",
        )
        env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"),
                   SHELL="/bin/bash", TERM="xterm-256color")
        try:
            subprocess.run([str(binary)], env=env, check=True)
            wid = wait(lambda: next(iter(windows() - old), None), "no terminal window")
            pid = int(xd("getwindowpid", wid))
            assert Path(f"/proc/{pid}/exe").resolve() == binary.resolve()
            process = os.pidfd_open(pid)
            xd("windowsize", "--sync", wid, 900, 550)
            xd("windowmove", "--sync", wid, 650, 100)
            xd("windowactivate", "--sync", wid)
            wait(lambda: (home / "ready").exists(), "Bash did not initialize")
            settle()
            clip = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
            xd("windowactivate", "--sync", wid)
            xd("mousemove", "--window", wid, 250, 220)
            xd("click", 1)
            settle()
            clip.set_text('printf pasted > "$HOME/paste"\nprintf block >> "$HOME/paste"', -1)
            keys("ctrl+shift+v")
            def dialog(title):
                return xd("search", "--all", "--onlyvisible", "--pid", xd("getwindowpid", wid),
                          "--name", "^" + title + "$", check=False)
            confirm = wait(lambda: dialog("Confirm paste"), "multiline paste was not gated")
            xd("windowactivate", "--sync", confirm)
            keys("Return")  # Cancel is the default.
            wait(lambda: not dialog("Confirm paste"), "default action did not cancel")
            xd("windowactivate", "--sync", wid)
            keys("Return")
            assert not (home / "paste").exists(), "canceled text reached Bash"
            clip.set_text("plain\x1btext", -1)
            keys("shift+Insert")
            blocked = wait(lambda: dialog("Paste blocked"), "control character paste was not rejected")
            xd("windowactivate", "--sync", blocked)
            keys("Return")
            wait(lambda: not dialog("Paste blocked"), "warning did not close")
            xd("windowactivate", "--sync", wid)
            if Gtk.Settings.get_default().get_property("gtk-enable-primary-paste"):
                primary = Gtk.Clipboard.get(Gdk.SELECTION_PRIMARY)
                primary.set_text("plain\x1btext", -1)
                xd("mousemove", "--window", wid, 250, 220)
                xd("click", 2)
                blocked = wait(lambda: dialog("Paste blocked"), "unsafe middle-click paste was not rejected")
                xd("windowactivate", "--sync", blocked)
                keys("Return")
                wait(lambda: not dialog("Paste blocked"), "primary warning did not close")
                xd("windowactivate", "--sync", wid)
            clip.set_text('printf "safe\ttab" > "$HOME/single"', -1)
            keys("ctrl+shift+v")
            assert not (home / "single").exists(), "single-line paste submitted itself"
            keys("Return")
            wait(lambda: (home / "single").exists(), "single-line paste failed")
            clip.set_text('printf pasted > "$HOME/paste"\nprintf block >> "$HOME/paste"', -1)
            keys("ctrl+shift+v")
            confirm = wait(lambda: dialog("Confirm paste"), "missing paste confirmation")
            xd("windowactivate", "--sync", confirm)
            win = GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(), int(confirm))
            xd("mousemove", "--window", confirm, win.get_width() * 3 // 4, win.get_height() - 20)
            xd("click", 1)
            wait(lambda: not dialog("Confirm paste"), "Paste button did not accept the dialog")
            xd("windowactivate", "--sync", wid)
            pasted = home / "paste"
            assert not pasted.exists(), "paste executed before Enter"
            keys("Return")
            wait(pasted.exists, "Enter did not submit multiline paste")
            assert pasted.read_text() == "pastedblock"
            ctl = ROOT / "shell/9paste"
            subprocess.run([ctl, "off"], env=env, check=True)
            clip.set_text('printf a > "$HOME/unverified"\nprintf b >> "$HOME/unverified"', -1)
            keys("ctrl+shift+v")
            settle()
            assert not dialog("Confirm paste")
            keys("Return")
            wait(lambda: (home / "unverified").read_text() == "ab" if
                 (home / "unverified").exists() else False, "opted-out paste failed")
            before = windows()
            (home / "ready").unlink(missing_ok=True)
            subprocess.run([str(binary)], env=env, check=True)
            other = wait(lambda: next(iter(windows() - before), None), "no second instance")
            other_process = os.pidfd_open(int(xd("getwindowpid", other)))
            try:
                wait(lambda: (home / "ready").exists(), "second shell did not start")
                xd("windowactivate", "--sync", other)
                clip.set_text('printf a > "$HOME/second"\nprintf b >> "$HOME/second"', -1)
                keys("ctrl+shift+v")
                settle()
                keys("Return")
                wait(lambda: (home / "second").exists() and (home / "second").read_text() == "ab",
                     "new instance did not retain multiline opt-out")
            finally:
                signal.pidfd_send_signal(other_process, signal.SIGTERM)
                os.close(other_process)
            xd("windowactivate", "--sync", wid)
            subprocess.run([ctl, "on"], env=env, check=True)
            keys("ctrl+shift+v")
            confirm = wait(lambda: dialog("Confirm paste"), "confirmation was not restored")
            xd("windowactivate", "--sync", confirm)
            keys("Escape")
            wait(lambda: not dialog("Confirm paste"), "confirmation did not close")
            xd("windowactivate", "--sync", wid)
            print("PASS: tab paste, hidden-control block, multiline consent, opt-out in two instances and re-enable")
            if paste_only:
                return

            def size():
                fields = dict(line.split("=", 1) for line in
                              xd("getwindowgeometry", "--shell", wid).splitlines())
                return int(fields["WIDTH"]), int(fields["HEIGHT"])

            original = size()
            type_text('printf restored > "$HOME/rollup"')
            for _ in range(2):
                keys("F12")
                width, height = size()
                assert width == original[0] and 0 < height < 120, (original, size())
                keys("F12")
                assert size() == original, (original, size())
            keys("Return")
            wait(lambda: (home / "rollup").exists(), "roll-up lost input or focus")
            print(f"PASS: F12 {original} -> {(width, height)} -> {original}, input preserved")
            keys("F11")
            fullscreen = size()
            keys("F12")
            assert size()[1] < 120, size()
            keys("F12")
            assert size() == fullscreen, (fullscreen, size())
            keys("F11")
            assert size() == original, (original, size())
            print("PASS: fullscreen roll-up and restore")
            foreign = GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(), int(wid))
            foreign.maximize()
            settle()
            maximized = size()
            assert maximized != original, "window did not maximize"
            keys("F12")
            assert size()[1] < 120, size()
            keys("F12")
            assert size() == maximized, (maximized, size())
            foreign.unmaximize()
            settle()
            assert size() == original, (original, size())
            print("PASS: maximized roll-up and restore")
            if rollup_only:
                return
            # Some WMs restore the size but move the window when unmaximizing.
            xd("windowmove", wid, 650, 100)
            settle()
            type_text("printf %s > \"$HOME/edit\" abcdef")
            win = GdkX11.X11Window.foreign_new_for_display(Gdk.Display.get_default(), int(wid))
            xd("mousemove", "--window", wid, win.get_width() // 2, win.get_height() - 60)
            xd("click", 1)
            keys("shift+Left", "shift+Left", "shift+Left", "shift+Right")
            keys("ctrl+shift+c")
            assert clip.wait_for_text() == "ef", "editor selection did not follow cursor"
            keys("Left")
            type_text("X")
            keys("Return")
            edited = home / "edit"
            wait(edited.exists, "edited command did not execute")
            assert edited.read_text() == "abcXdef", "plain arrow moved from old shell cursor"
            print("PASS: shell cursor, selection reversal, copy and mid-command edit")
            result = home / "multiline"
            type_text("if true; then")
            keys("Return")
            type_text('printf continued > "$HOME/multiline"; fi')
            keys("Return")
            wait(result.exists, "Enter did not execute the completed if block")
            assert result.read_text() == "continued"
            print("PASS: Enter continues incomplete syntax")
            type_text("printf '\\033[2J\\033[Habcdef\\r\\n'; : > \"$HOME/rendered\"")
            keys("Return")
            wait(lambda: (home / "rendered").exists(), "test output did not render")
            settle()
            x, y, left, top = terminal_origin(wid)

            # Clicking earlier output must anchor at that click, not at the prompt.
            # Monospace 10 uses 8x17 cells on the default 96-DPI GTK display.
            probe = Gtk.Window()
            term = Vte.Terminal()
            term.set_font(Pango.FontDescription.from_string("Monospace 10"))
            probe.add(term)
            probe.show_all()
            settle()
            cw, ch = term.get_char_width(), term.get_char_height()
            probe.destroy()
            xd("windowactivate", "--sync", wid)
            clip = Gtk.Clipboard.get(Gdk.SELECTION_CLIPBOARD)
            clip.set_text("NO SELECTION", -1)
            xd("mousemove", "--sync", x + left + 1 + int(2.2 * cw), y + top + ch // 3)
            xd("click", 1)
            keys("shift+Right", "shift+Right", "ctrl+shift+c")
            actual = clip.wait_for_text()
            assert actual == "cd", f"clicked output selected {actual!r}, expected 'cd'"
            pix = capture(wid, "shift-arrow.png")
            highlights = sum(
                1 for py in range(top, top + ch) for px in range(left + 2 * cw, left + 4 * cw)
                if (lambda rgb: rgb[2] > rgb[0] + 20 and rgb[2] > rgb[1] + 10)(
                    pixel(pix, px, py))
            )
            assert highlights > cw * ch // 2, "selected text has no visible highlight"
            keys("shift+Left", "ctrl+shift+c")
            assert clip.wait_for_text() == "c", "selection reversal copied the wrong text"
            xd("click", 3)
            settle()
            capture(wid, "context-selection.png")
            keys("Escape", "ctrl+shift+c")
            assert clip.wait_for_text() == "c", "opening context menu lost selection"
            print("PASS: clicked-output selection, visible highlight, reversal, context copy")
            if selection_only:
                return

            keys("Escape")
            type_text("clear")
            keys("Return")
            settle()
            type_text("uiop")
            keys("shift+Left", "shift+Left")
            clip.set_text("NO SELECTION", -1)
            keys("ctrl+shift+c")
            assert clip.wait_for_text() == "op", "clear redirected selection to scrollback"
            keys("ctrl+c")
            print("PASS: shell cursor and selection after clear")
            source = FileSource()
            files = [home / "a b.txt", home / "it's $(touch PWNED) 界.txt"]
            for path in files:
                path.touch()

            def prepare_output(name):
                result = home / name
                command = (
                    "python3 -c " + shlex.quote(
                        "import json,sys; json.dump(sys.argv[1:],open("
                        + repr(str(result)) + ",'w'))"
                    ) + " "
                )
                type_text(command)
                return result

            xd("windowactivate", "--sync", wid)
            result = prepare_output("dropped.json")
            type_text("tail")
            keys("Left", "Left", "Left", "Left")
            source.drop(files, x + 200, y + top + ch)
            capture(wid, "file-drop.png")
            assert not result.exists(), "drop unexpectedly executed the command"
            keys("Return")
            wait(result.exists, "dropped paths did not reach Bash")
            assert json.loads(result.read_text()) == [*map(str, files), "tail"]
            assert not (home / "PWNED").exists(), "filename was interpreted as shell code"
            print("PASS: multiple file drop, spaces, apostrophe, Unicode, no execution")

            # Leave a command in the left pane, then focus a newly split right pane.
            result = prepare_output("split.json")
            keys("ctrl+shift+o")
            settle()
            source.drop([home], x + 200, y + top + ch)
            keys("Return")
            wait(result.exists, "drop did not focus and insert into the target pane")
            assert json.loads(result.read_text()) == [str(home)]
            capture(wid, "split-drop.png")
            print("PASS: directory drop into an unfocused split pane")
        finally:
            if source:
                source.window.destroy()
            if process is not None:
                try:
                    signal.pidfd_send_signal(process, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                os.close(process)
            if previous:
                xd("windowactivate", previous, check=False)
            settle()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=ROOT / "terminal9")
    parser.add_argument("--selection-only", action="store_true")
    parser.add_argument("--rollup-only", action="store_true")
    parser.add_argument("--paste-only", action="store_true")
    args = parser.parse_args()
    run(args.binary, args.selection_only, args.rollup_only, args.paste_only)
