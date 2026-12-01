#!/usr/bin/python3 -I
"""sudo -A helper. stdout is exclusively sudo's private password pipe."""
import os
import resource
import sys

import gi
gi.require_version("Gtk", "3.0")
gi.require_version("Gdk", "3.0")
from gi.repository import Gdk, Gtk

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
dlg = Gtk.Dialog(title="Terminal9 network authentication")
dlg.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Authenticate", Gtk.ResponseType.OK)
dlg.set_default_response(Gtk.ResponseType.OK)
box = dlg.get_content_area()
box.set_border_width(16)
box.set_spacing(8)
box.add(Gtk.Label(label=sys.argv[1] if len(sys.argv) > 1 else "Sudo password:"))
box.add(Gtk.Label(label="Press Esc to cancel without granting authorization."))
entry = Gtk.Entry()
entry.set_visibility(False)
entry.set_input_purpose(Gtk.InputPurpose.PASSWORD)
entry.set_activates_default(True)
box.add(entry)
def key(_widget, event):
    if event.keyval == Gdk.KEY_Escape:
        dlg.response(Gtk.ResponseType.CANCEL)
        return True
    return False
dlg.connect("key-press-event", key)
dlg.show_all()
entry.grab_focus()
if dlg.run() != Gtk.ResponseType.OK:
    entry.set_text("")
    sys.exit(1)
password = bytearray(entry.get_text().encode())
entry.set_text("")
if not password:
    sys.exit(1)
os.write(1, bytes(password) + b"\n")
password[:] = b"\0" * len(password)
