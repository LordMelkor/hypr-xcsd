"""Minimize gate for x11-csd windows. Run only inside a disposable compositor.

The fixture acts like an app's own minimize button: it sends ICCCM
WM_CHANGE_STATE IconicState (what XIconifyWindow sends) when it sees a button
release. The plugin must announce that as Hyprland's minimize request (socket2
"minimized>>ADDRESS,1", Lua window.minimize) only right after a click on the
focused, x11-csd window, once per click. While the desktop keeps the window on
a special workspace the app is told nothing (as after Super + M), so it keeps
drawing; when the window comes back it is told iconic, then normal only after
the fixture answers the plugin's _NET_WM_PING. A refused iconify gets the same
round trip at once (Qt's minimize latch needs it). The compositor's config must float
the fixture:

  hl.window_rule({ name = "fixture-float", match = { title = "^xcsd min.*" }, float = true })

With XCSD_EXPECT_DOCK=1 the run also checks that xcsd.lua's routing moved the
window to special:minimized (needs Omarchy's minimize script and a dock).
Each step that waits writes "WAIT <n> <what>" to $XCSD_STATUS (and the window
title); click once inside the window. "DONE" or "FAIL ..." ends the run.

  XCSD_DISPOSABLE=1 XCSD_STATUS=/path/status python3 tests/x11-minimize.py
"""
import ctypes as C
import json
import os
import socket
import subprocess
import time

assert os.environ.get('XCSD_DISPOSABLE') == '1', 'disposable session required'
STATUS = os.environ.get('XCSD_STATUS')
EXPECT_DOCK = os.environ.get('XCSD_EXPECT_DOCK') == '1'
lib = C.CDLL('libX11.so.6')
ptr, ul, integer = C.c_void_p, C.c_ulong, C.c_int


def api(name, restype, args):
    f = getattr(lib, name)
    f.restype = restype
    f.argtypes = args
    return f


open_display = api('XOpenDisplay', ptr, [C.c_char_p])
for _ in range(200):
    d = open_display(None)
    if d:
        break
    time.sleep(.05)
assert d, 'no X display'
root = api('XDefaultRootWindow', ul, [ptr])(d)
create = api('XCreateSimpleWindow', ul, [ptr, ul, integer, integer, C.c_uint, C.c_uint, C.c_uint, ul, ul])
atom = lambda n: api('XInternAtom', ul, [ptr, C.c_char_p, integer])(d, n.encode(), 0)
store_name = api('XStoreName', integer, [ptr, ul, C.c_char_p])
mapwin = api('XMapWindow', integer, [ptr, ul])
destroy = api('XDestroyWindow', integer, [ptr, ul])
select_input = api('XSelectInput', integer, [ptr, ul, C.c_long])
pending = api('XPending', integer, [ptr])
sync = lambda: api('XSync', integer, [ptr, integer])(d, 0)
change = api('XChangeProperty', integer, [ptr, ul, ul, ul, integer, integer, ptr, integer])
delete = api('XDeleteProperty', integer, [ptr, ul, ul])
get_prop = api('XGetWindowProperty', integer, [ptr, ul, ul, C.c_long, C.c_long, integer, ul, C.POINTER(ul),
                                               C.POINTER(integer), C.POINTER(ul), C.POINTER(ul), C.POINTER(ptr)])
xfree = api('XFree', integer, [ptr])
MOTIF, CHANGE_STATE, WM_STATE = atom('_MOTIF_WM_HINTS'), atom('WM_CHANGE_STATE'), atom('WM_STATE')
PROTOCOLS, PING = atom('WM_PROTOCOLS'), atom('_NET_WM_PING')
WITHDRAWN, NORMAL, ICONIC = 0, 1, 3


class Client(C.Structure):
    _fields_ = [('type', integer), ('serial', ul), ('send_event', integer), ('display', ptr), ('window', ul),
                ('message_type', ul), ('format', integer), ('data', C.c_long * 5)]


class Event(C.Union):
    _fields_ = [('type', integer), ('xclient', Client), ('pad', C.c_long * 24)]


next_event = api('XNextEvent', integer, [ptr, C.POINTER(Event)])
send_event = api('XSendEvent', integer, [ptr, ul, integer, C.c_long, C.POINTER(Event)])


def status(line):
    if STATUS:
        with open(STATUS, 'a') as f:
            f.write(line + '\n')
    print(line, flush=True)


def ctl(*args):
    return subprocess.check_output(['hyprctl', *args], text=True)


# Hyprland's event socket: the plugin posts "minimized>>ADDRESS,1" there.
sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
sock.connect(os.path.join(os.environ['XDG_RUNTIME_DIR'], 'hypr', os.environ['HYPRLAND_INSTANCE_SIGNATURE'],
                          '.socket2.sock'))
sock.setblocking(False)
buf = b''


def minimized_events():
    global buf
    try:
        while True:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
    except BlockingIOError:
        pass
    *lines, buf = buf.split(b'\n')
    return [l.decode().split('>>', 1)[1] for l in lines if l.startswith(b'minimized>>')]


def make_window(title, no_decorations=True):
    w = create(d, root, 200, 200, 400, 250, 0, 0, 0xffffff)
    store_name(d, w, title.encode())
    if no_decorations:
        values = (ul * 5)(2, 0, 0, 0, 0)
        change(d, w, MOTIF, MOTIF, 32, 0, C.cast(values, ptr), 5)
        protocols = (ul * 1)(PING)  # answers pings itself, like Qt and GTK
        change(d, w, PROTOCOLS, 4, 32, 0, C.cast(protocols, ptr), 1)  # XA_ATOM
    select_input(d, w, (1 << 2) | (1 << 3) | (1 << 22))  # ButtonPress|ButtonRelease|PropertyChange (pings use it)
    mapwin(d, w)
    sync()
    return w


def client(title):
    return next((c for c in json.loads(ctl('clients', '-j')) if c.get('title') == title), None)


def wait_client(title, pred, label, timeout=2.0):
    end = time.time() + timeout
    c = None
    while time.time() < end:
        c = client(title)
        if c and pred(c):
            return c
        time.sleep(.02)
    raise AssertionError((label, c))


def iconify(w, state=ICONIC):
    e = Event()
    e.xclient.type = 33
    e.xclient.display = d
    e.xclient.window = w
    e.xclient.message_type = CHANGE_STATE
    e.xclient.format = 32
    e.xclient.data[:] = [state, 0, 0, 0, 0]
    send_event(d, root, 0, 0x180000, C.byref(e))  # SubstructureRedirect|SubstructureNotify, as XIconifyWindow
    sync()


def wait_click(w, title, n, what, timeout=60):
    store_name(d, w, title.encode())
    status(f'WAIT {n} {what}')
    end = time.time() + timeout
    e = Event()
    while time.time() < end:
        while pending(d):
            next_event(d, C.byref(e))
            if e.type == 5 and e.xclient.window == w:  # ButtonRelease on this window (same field offset)
                status(f'GOT {n}')
                return
        time.sleep(.01)
    raise AssertionError(f'no click for step {n}')


def wait_ping(w, timeout=1.0):
    end = time.time() + timeout
    e = Event()
    while time.time() < end:
        while pending(d):
            next_event(d, C.byref(e))
            m = e.xclient
            if e.type == 33 and m.window == w and m.message_type == PROTOCOLS and m.data[0] == PING:
                return e
        time.sleep(.005)
    raise AssertionError('no _NET_WM_PING after the iconic report')


def pong(e):
    # EWMH: the client sends the ping back to the root window, as Qt and GTK do.
    e.xclient.window = root
    send_event(d, root, 0, 0x180000, C.byref(e))
    sync()


def wm_state(w):
    t, f, n, after = ul(), integer(), ul(), ul()
    data = ptr()
    get_prop(d, w, WM_STATE, 0, 2, 0, WM_STATE, C.byref(t), C.byref(f), C.byref(n), C.byref(after), C.byref(data))
    value = C.cast(data, C.POINTER(ul))[0] if data and n.value else None
    if data:
        xfree(data)
    return value


def wait_wm_state(w, expected, label):
    for _ in range(100):
        if wm_state(w) == expected:
            return
        time.sleep(.02)
    raise AssertionError((label, 'WM_STATE', wm_state(w)))


def expect_events(address, n, label, settle=0.6):
    time.sleep(settle)
    got = [e for e in minimized_events() if e.startswith(address[2:] + ',')]
    assert len(got) == n and all(e.endswith(',1') for e in got), (label, got)


results = []
T, O = 'xcsd min fixture', 'xcsd min other'
win = make_window(T)
other = make_window(O, no_decorations=False)
try:
    c = wait_client(T, lambda c: 'x11-csd' in c['tags'] and c['floating'], 'tagged floating fixture')
    addr = c['address']
    wait_client(O, lambda c: 'x11-csd' not in c['tags'], 'decorated second window')
    minimized_events()

    # A refused iconify on the focused window: no minimize, but the app is
    # told iconic and then normal (Qt ignores minimize until it sees both),
    # and normal waits for its answer to a ping sent after the iconic report.
    ctl('dispatch', 'hl.dsp.focus({ window = "address:%s" })' % addr)
    wait_client(T, lambda c: c['focusHistoryID'] == 0, 'fixture focused')
    iconify(win)
    ping = wait_ping(win)
    assert wm_state(win) == ICONIC, ('iconic is reported before the ping', wm_state(win))
    time.sleep(.8)
    assert wm_state(win) == ICONIC, ('normal waits for the answer', wm_state(win))
    pong(ping)
    answered = time.time()
    wait_wm_state(win, NORMAL, 'normal after the answer')
    assert time.time() - answered < .5, ('normal follows the answer, not the 2 s timeout', time.time() - answered)
    expect_events(addr, 0, 'iconify with no click is ignored')
    results.append('no click: ignored; told iconic, then normal once it answered the ping')

    wait_click(win, T, 1, 'click, then iconify twice')
    iconify(win)
    iconify(win)
    expect_events(addr, 1, 'click + iconify announces one minimize')
    results.append('click + IconicState: one minimize request, second needs a new click')

    if EXPECT_DOCK:
        wait_client(T, lambda c: c['workspace']['name'] == 'special:minimized', 'routed to the dock')
        time.sleep(.5)
        assert wm_state(win) != ICONIC, ('a parked app is told nothing, so it keeps drawing', wm_state(win))
        ctl('dispatch', 'hl.dsp.window.move({ workspace = "%s", follow = true, window = "address:%s" })'
            % (c['workspace']['id'], addr))
        wait_client(T, lambda c: c['workspace']['name'] != 'special:minimized', 'brought back')
        ping = wait_ping(win)
        assert wm_state(win) == ICONIC, ('back: iconic is reported before the ping', wm_state(win))
        pong(ping)
        wait_wm_state(win, NORMAL, 'the app is told it is normal again')
        results.append('xcsd.lua routing: moved to special:minimized, told nothing while parked, '
                       'iconic then normal when back')

    wait_click(win, T, 2, 'click, then Normal and Withdrawn requests')
    iconify(win, NORMAL)
    iconify(win, WITHDRAWN)
    expect_events(addr, 0, 'Normal/Withdrawn are not minimize')
    results.append('NormalState / WithdrawnState: ignored')

    wait_click(win, T, 3, 'click, then a late iconify')
    time.sleep(1.4)
    iconify(win)
    expect_events(addr, 0, 'iconify well after a click is ignored')
    results.append('late iconify: ignored')

    # An app that iconifies itself when it loses focus (some fullscreen games).
    wait_click(win, T, 4, 'click, then focus moves away before iconify')
    ctl('dispatch', 'hl.dsp.focus({ window = "address:%s" })' % client(O)['address'])
    wait_client(O, lambda c: c['focusHistoryID'] == 0, 'other window focused')
    iconify(win)
    expect_events(addr, 0, 'iconify after focus loss is ignored')
    results.append('iconify after losing focus: ignored')

    delete(d, win, MOTIF)
    sync()
    wait_client(T, lambda c: 'x11-csd' not in c['tags'], 'hint removed untags')
    wait_click(win, T, 5, 'click on untagged window')
    iconify(win)
    expect_events(addr, 0, 'untagged window is left to Hyprland')
    results.append('untagged: ignored')

    print(json.dumps({'passed': results}, indent=2), flush=True)
    status('DONE')
except BaseException as ex:
    status(f'FAIL {ex!r}')
    raise
finally:
    destroy(d, win)
    destroy(d, other)
    sync()
    api('XCloseDisplay', integer, [ptr])(d)
