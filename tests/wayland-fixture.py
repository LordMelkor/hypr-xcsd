#!/usr/bin/env python3
"""Small native GTK fixture; run with python3 -I, MODE and TITLE.

JSON commands on stdin: controls, minimize, minimize-twice, maximize,
unmaximize, child, quit.
Settings are local to this process. No desktop settings are written.
"""
import json
import subprocess
import sys

import gi

MODE, TITLE = sys.argv[1:3]
if MODE not in ('gtk4', 'gtk3-headerbar', 'gtk3-plain'):
    raise SystemExit('expected gtk4, gtk3-headerbar or gtk3-plain')
GTK4 = MODE == 'gtk4'
gi.require_version('Gtk', '4.0' if GTK4 else '3.0')
from gi.repository import Gio, GLib, Gtk  # noqa: E402


def emit(event, **values):
    print(json.dumps({'event': event, 'mode': MODE, **values}), flush=True)


def children(widget):
    if GTK4:
        child = widget.get_first_child()
        while child:
            yield child
            child = child.get_next_sibling()
    elif isinstance(widget, Gtk.Container):
        all_children = []
        widget.forall(lambda child: all_children.append(child))
        yield from all_children


def controls():
    found = []

    def walk(widget):
        classes = list(widget.get_css_classes() if GTK4 else widget.get_style_context().list_classes())
        if isinstance(widget, Gtk.Button) and widget.get_mapped():
            kind = next((name for name in ('minimize', 'maximize', 'close') if name in classes), None)
            # GTK3's controls also have these classes; do not count arbitrary
            # content buttons or unmapped controls retained by the toolkit.
            if kind:
                if GTK4:
                    ok, bounds = widget.compute_bounds(window)
                    rect = [bounds.get_x(), bounds.get_y(), bounds.get_width(), bounds.get_height()] if ok else None
                else:
                    xy = widget.translate_coordinates(window, 0, 0)
                    rect = [*xy, widget.get_allocated_width(), widget.get_allocated_height()] if xy else None
                found.append({'kind': kind, 'classes': classes, 'rect': rect,
                              'sensitive': widget.get_sensitive()})
        for child in children(widget):
            walk(child)

    walk(window)
    emit('controls', buttons=found, saved_size=list(window.get_default_size()), width=window.get_allocated_width(), height=window.get_allocated_height(),
         surface_transform=list(window.get_surface_transform()) if GTK4 else None,
         maximized=window.is_maximized() if GTK4 else bool(window.get_window().get_state() & 4))
    return False


def command(source, condition):
    line = sys.stdin.readline()
    if not line:
        app.quit()
        return False
    try:
        request = json.loads(line)
        op = request['command']
        if op == 'controls':
            controls()
        elif op == 'child':
            # Swallow uses real process ancestry. Keep the child's stdin open
            # and let the driver close both windows as one process group.
            window.child_process = subprocess.Popen(
                [sys.executable, '-I', __file__, 'gtk3-plain', TITLE + '-child'],
                stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        elif op == 'quit':
            app.quit()
        elif op in ('minimize', 'minimize-twice'):
            for _ in range(2 if op == 'minimize-twice' else 1):
                (window.minimize if GTK4 else window.iconify)()
        elif op in ('maximize', 'unmaximize'):
            getattr(window, op)()
        else:
            raise ValueError(op)
        emit('command', command=op)
    except Exception as error:
        emit('error', error=str(error))
    return True


def activate(application):
    global window
    settings = Gtk.Settings.get_default()
    settings.set_property('gtk-decoration-layout', ':minimize,maximize,close')
    window = Gtk.ApplicationWindow(application=application, title=TITLE)
    size = tuple(map(int, sys.argv[3:5])) if len(sys.argv) > 3 else (800, 560)
    window.set_default_size(*size)
    if GTK4 or MODE == 'gtk3-headerbar':
        header = Gtk.HeaderBar()
        header.set_decoration_layout(':minimize,maximize,close')
        if GTK4:
            header.set_show_title_buttons(True)
        else:
            header.set_show_close_button(True)
            header.set_title(TITLE)
        window.set_titlebar(header)
        window.set_title(TITLE)
    label = Gtk.Label(label='Native Wayland window controls: ' + MODE)
    (window.set_child if GTK4 else window.add)(label)
    window.connect('map', lambda *_: (emit('map'), GLib.timeout_add(200, controls)))
    GLib.io_add_watch(sys.stdin, GLib.IO_IN | GLib.IO_HUP, command)
    if GTK4:
        window.present()
    else:
        window.show_all()


# GTK otherwise uses the executable's name as its Wayland app_id.
GLib.set_prgname('xcsd.fixture.' + MODE)
app = Gtk.Application(application_id='xcsd.fixture.' + MODE, flags=Gio.ApplicationFlags.NON_UNIQUE)
app.connect('activate', activate)
raise SystemExit(app.run([sys.argv[0]]))
