#!/usr/bin/env python3
"""Native Wayland CSD end-to-end checks in a hidden, disposable Hyprland.

    make && python3 tests/wayland-csd.py

Uses the sibling hypr-edgesnap nested harness and its prebuilt vptr. Override
them with XCSD_NESTED_HARNESS / XCSD_VPTR; HYPR_XCSD_SO selects the plugin.
XCSD_WAYLAND_MODES selects a comma-separated subset of toolkits. Installed
foot and Chrome are tested by default; missing optional clients are SKIP.
XCSD_WAYLAND_LOG_DIR copies private nested/fixture logs before cleanup.

Only the disposable compositor's test pattern is sampled with grim.
No host captures, host input, hyprpm, host settings or theme changes. The
only host mutation is the harness's temporary rule hiding its nested output.
The no_bar rule registered for each tag is checked, not the drawn bar;
the Hyprbar decoration being attached is checked separately. GTK coordinates
come from the mapped widget tree and surface transform. Chrome's controls
use its default Linux frame geometry. Client traces show which request a
button sent. A test-only server logger records the configure state arrays.
"""
import importlib.util
import json
import os
from pathlib import Path
import queue
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
HARNESS = Path(os.environ.get('XCSD_NESTED_HARNESS', ROOT.parent / 'hypr-edgesnap/tests/nested/drag.py'))
PLUGIN = Path(os.environ.get('HYPR_XCSD_SO', ROOT / 'hypr-xcsd.so')).resolve()
TITLEBARS = Path('/usr/lib/omarchy-hyprland-titlebars/titlebars.so')
RESULTS = []


def check(condition, label, detail=None):
    RESULTS.append({'check': label, 'passed': bool(condition), **({'detail': detail} if not condition else {})})
    print(('PASS ' if condition else 'FAIL ') + label + (': ' + str(detail) if not condition else ''), flush=True)
    return bool(condition)


def wait_for(get, predicate=bool, timeout=3):
    end = time.monotonic() + timeout
    value = None
    while time.monotonic() < end:
        value = get()
        if predicate(value):
            return value
        time.sleep(.04)
    return value


def tags(client):
    return {t.rstrip('*') for t in client.get('tags', [])}


def config():
    # xcsd.lua's startup hook manages the real installation. Suppress just
    # that hook in this disposable session: the test must never run hyprpm.
    return '''
-- 0.57.2 getprop does not expose plugin rule properties. Capture only the
-- no_bar rules in this controlled config so their effective tag match can
-- be evaluated independently of the plugin's tagging decision.
_test_bar_rules = {}
local window_rule = hl.window_rule
hl.window_rule = function(rule)
  if rule["hyprbars:no_bar"] ~= nil then table.insert(_test_bar_rules, rule) end
  return window_rule(rule)
end
hl.config({ general = { gaps_in = 5, gaps_out = 10, border_size = 2 },
  -- The host hides the nested output. Background frame feedback while a
  -- client is minimized lets Chrome apply its restore configure afterwards.
  misc = { disable_hyprland_logo = true, disable_splash_rendering = true, render_unfocused_fps = 60,
           enable_swallow = true, swallow_regex = "^xcsd.fixture.gtk4$" },
  animations = { enabled = false }, xwayland = { enabled = false },
  debug = { disable_logs = false, log_damage = true } })
hl.monitor({ output = "", mode = "2560x1080", position = "0x0", scale = 1 })
hl.window_rule({ match = { class = ".*" }, float = true, move = "700 220", render_unfocused = true })
hl.window_rule({ match = { title = "^xcsd-wayland-xdg-server$" }, move = "500 220" })
hl.window_rule({ name = "fixture-size", match = { class = ".*" }, size = "800 560" })
hl.window_rule({ match = { class = ".*" }, suppress_event = "maximize" })
hl.plugin.load(%s)
assert(hl.plugin.hyprbars, "real titlebar plugin failed to load")
hl.config({ plugin = { hyprbars = {
  enabled = true, workspace_tag = "omarchy-titlebar", bar_height = 30,
  bar_color = "rgb(202020)", col = { text = "rgb(ffffff)" },
  bar_text_font = "monospace", bar_text_size = 12, bar_text_weight = "normal",
  bar_text_align = "left", bar_buttons_alignment = "right",
  bar_part_of_window = true, bar_precedence_over_border = true,
  bar_padding = 10, bar_button_padding = 8, button_rounding = 0, icon_on_hover = false,
} } })
hl.window_rule({ match = { class = ".*" }, tag = "+omarchy-titlebar" })
hl.window_rule({ match = { tag = "pip" }, ["hyprbars:no_bar"] = true })
for _, b in ipairs({ { "×", "close" }, { "◫", "tile" }, { "□", "maximize" }, { "−", "minimize" } }) do
  hl.plugin.hyprbars.add_button({ bg_color = "rgba(00000000)", fg_color = "rgb(ffffff)",
    size = 20, icon = b[1], shape = b[2], action = "true" })
end
local on = hl.on
hl.on = function(event, callback, ...) if event ~= "hyprland.start" then return on(event, callback, ...) end end
dofile(%s)
hl.on = on
hl.window_rule = window_rule
-- Separate evidence for the Lua event, independent of xcsd.lua's routing.
_test_minimized = {}
hl.on("window.minimize", function(window, minimized)
  if window and minimized then
    _test_minimized[window.address] = (_test_minimized[window.address] or 0) + 1
  end
end)
''' % (json.dumps(str(TITLEBARS)), json.dumps(str(ROOT / 'xcsd.lua')))


class Events:
    def __init__(self, nested):
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.connect(str(nested.runtime / 'hypr' / nested.env['HYPRLAND_INSTANCE_SIGNATURE'] / '.socket2.sock'))
        self.socket.setblocking(False)
        self.buffer = b''
        self.lines = []

    def count(self, address):
        try:
            while chunk := self.socket.recv(65536):
                self.buffer += chunk
        except BlockingIOError:
            pass
        *lines, self.buffer = self.buffer.split(b'\n')
        self.lines.extend(line.decode(errors='replace') for line in lines)
        return sum(line == 'minimized>>' + address.removeprefix('0x') + ',1' for line in self.lines)


class Fixture:
    def __init__(self, nested, mode, saved_size=()):
        self.nested, self.mode = nested, mode
        self.title = 'xcsd-wayland-' + mode
        self.messages = queue.Queue()
        self.logpath = nested.runtime / (mode + '.protocol.log')
        if self.logpath.exists():
            self.logpath = nested.runtime / (mode + '-lifecycle.protocol.log')
        self.log = self.logpath.open('w')
        env = {**nested.env, 'WAYLAND_DISPLAY': nested.wayland, 'GDK_BACKEND': 'wayland',
               'WAYLAND_DEBUG': 'client', 'XDG_SESSION_TYPE': 'wayland', 'NO_AT_BRIDGE': '1',
               'GSETTINGS_BACKEND': 'keyfile', 'XDG_CONFIG_HOME': str(nested.home / '.config')}
        if mode.startswith('gtk'):
            command = [sys.executable, '-I', str(ROOT / 'tests/wayland-fixture.py'), mode, self.title, *map(str, saved_size)]
        elif mode.startswith('xdg-'):
            command = [str(nested.runtime / 'wayland-map'), self.title, mode.removeprefix('xdg-')]
        elif mode == 'foot':
            command = ['foot', '--app-id=xcsd.fixture.foot', '-T', self.title, 'sleep', 'infinity']
        else:
            command = ['google-chrome-stable', '--user-data-dir=' + str(nested.runtime / 'chrome-profile'),
                       '--class=xcsd.fixture.chrome', '--ozone-platform=wayland', '--no-first-run',
                       '--no-default-browser-check', '--disable-gpu', '--force-device-scale-factor=1',
                       '--window-size=800,560', 'about:blank']
        self.proc = subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=self.log, text=True, start_new_session=True)
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()
        self.address = None

    def read(self):
        for line in self.proc.stdout:
            try:
                self.messages.put(json.loads(line))
            except ValueError:
                pass

    def client(self):
        for c in json.loads(self.nested.ctl('-j', 'clients') or '[]'):
            if (self.address and c['address'] == self.address) or (not self.address and (
                    c.get('title') == self.title or (self.mode == 'chrome' and c.get('class') == 'xcsd.fixture.chrome'))):
                return c

    def command(self, command, event='command'):
        while not self.messages.empty():
            self.messages.get_nowait()
        self.proc.stdin.write(json.dumps({'command': command}) + '\n')
        self.proc.stdin.flush()
        end = time.monotonic() + 3
        while time.monotonic() < end:
            try:
                message = self.messages.get(timeout=.1)
            except queue.Empty:
                continue
            if message['event'] == 'error':
                raise RuntimeError(message)
            if message['event'] == event:
                return message
        raise RuntimeError(f'{self.mode}: no fixture reply for {command}')

    def protocol(self):
        return self.logpath.read_text(errors='replace')

    def request_count(self, request):
        return len(re.findall(r'xdg_toplevel[#@]\d+\.' + request + r'\(', self.protocol()))

    def button_point(self, kind):
        c = self.client()
        if self.mode == 'chrome':
            # The right edge of Chrome's three 32px buttons is the edge of
            # the xdg window geometry, inside its floating shadow margins.
            _, _, width, _ = self.geometry()
            offset = {'minimize': 80, 'maximize': 48}[kind]
            return c['at'][0] + width - offset, c['at'][1] + 18
        report = self.command('controls', event='controls')
        button = next((b for b in report['buttons'] if b['kind'] == kind and b['sensitive'] and b['rect']), None)
        if not button:
            raise RuntimeError(f'no mapped {kind} control: {report}')
        x, y, w, h = button['rect']
        # GTK4 reports widget bounds inside the margin, GTK3 includes it.
        # Convert surface coordinates to the visible xdg window rectangle.
        gx, gy, _, _ = self.geometry()
        tx, ty = report['surface_transform'] or (0, 0)
        return round(c['at'][0] + x + w / 2 + tx - gx), round(c['at'][1] + y + h / 2 + ty - gy)

    def geometry(self):
        geometries = re.findall(r'xdg_surface[#@]\d+\.set_window_geometry\((-?\d+), (-?\d+), (\d+), (\d+)\)', self.protocol())
        if not geometries:
            raise RuntimeError('no xdg_surface.set_window_geometry in fixture protocol trace')
        return tuple(map(int, geometries[-1]))

    def close(self):
        try:
            os.killpg(self.proc.pid, signal.SIGTERM)
            self.proc.wait(3)
        except (ProcessLookupError, subprocess.TimeoutExpired):
            pass
        try:
            os.killpg(self.proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.proc.wait()
        self.proc.stdin.close()
        self.proc.stdout.close()
        self.log.close()


def focus(nested, fixture):
    nested.eval('hl.dispatch(hl.dsp.focus({ window = "address:%s" }))' % fixture.address)
    return wait_for(fixture.client, lambda c: c and c.get('focusHistoryID') == 0)


def restore(nested, fixture):
    nested.eval('hl.dispatch(hl.dsp.window.move({ workspace = "1", follow = true, window = "address:%s" }))' % fixture.address)
    focus(nested, fixture)
    c = wait_for(fixture.client, lambda c: c and c['workspace']['id'] == 1 and c.get('focusHistoryID') == 0)
    time.sleep(.2)  # deliver configure/activation before reading button layout
    return c


def click(pointer, point):
    # A focus warp can move the compositor cursor while the absolute input
    # device keeps its previous position. Force fresh motion before a repeat
    # click at the same widget coordinates.
    pointer.send('move %d %d' % (point[0] - 3, point[1] + 3))
    pointer.send('move %d %d' % point)
    pointer.send('wait 80')
    pointer.send('down')
    pointer.send('wait 60')
    pointer.send('up')
    pointer.send('wait 180')


def lua_count(nested, address):
    return int(nested.value('_test_minimized[%s] or 0' % json.dumps(address)))


def effective_no_bar(nested, fixture):
    value = nested.ctl('getprop', 'address:' + fixture.address, 'hyprbars:no_bar').strip()
    if value in ('0', '1', 'true', 'false'):
        return value in ('1', 'true'), 'getprop'
    # There are no source/plugin property probes in this test. All no_bar
    # rules must be exact tag matches; fail if a config change invalidates
    # this limited evaluator. Registered decorations prove the real plugin
    # attached, while this checks its effective rule (not rendered pixels).
    expression = '''(function()
      local w = hl.get_windows({ address = %s })[1]
      if not w then return "missing-window" end
      local hidden = false
      for _, rule in ipairs(_test_bar_rules) do
        local match = rule.match or {}
        if not match.tag then return "unsupported-rule" end
        for key, _ in pairs(match) do if key ~= "tag" then return "unsupported-rule" end end
        for _, tag in ipairs(w.tags) do
          if tag:gsub("%%*$", "") == match.tag then
            if type(rule["hyprbars:no_bar"]) ~= "boolean" then return "unsupported-value" end
            hidden = rule["hyprbars:no_bar"]
          end
        end
      end
      return tostring(hidden)
    end)()''' % json.dumps(fixture.address)
    result = nested.value(expression)
    return (result == 'true' if result in ('true', 'false') else None), 'matched registered rules: ' + result


# xdg-shell stable, enum xdg_toplevel.state.
MAXIMIZED, FULLSCREEN, TILED = 1, 2, {5, 6, 7, 8}


def configure_states(fixture):
    # Match the fixture's connection and toplevel, including after a reload.
    pid = fixture.client()['pid']
    top = re.search(r'xdg_toplevel[#@](\d+)\.configure\(', fixture.protocol())
    if not top:
        return []
    lines = fixture.nested.configures.read_text().splitlines()
    return [set(map(int, row[2:])) for row in map(str.split, lines) if row[:2] == [str(pid), top[1]]]


def maximize_cycle(fixture, pointer):
    mode = fixture.mode
    normal = fixture.client()
    def full_size(box):
        return list(box[2:]) == normal['size']

    normal_frame = wait_for(fixture.geometry, full_size)
    check(full_size(normal_frame), mode + ': client frame matches the full layout size', normal_frame)
    states = configure_states(fixture)
    check(normal['fullscreen'] == normal['fullscreenClient'] == 0 and states and all(MAXIMIZED not in s and s.isdisjoint(TILED) for s in states),
          mode + ': floating configures start unmaximized and untiled', states)
    for step, expected in enumerate((1, 0, 1, 0), 1):
        label = f'{mode}: click {step} ' + ('maximize' if expected else 'restore')
        request = 'set_maximized' if expected else 'unset_maximized'
        before = fixture.request_count(request)
        count = len(configure_states(fixture))
        click(pointer, fixture.button_point('maximize'))
        c = wait_for(fixture.client, lambda c: c and c['fullscreen'] == c['fullscreenClient'] == expected)
        check(fixture.request_count(request) > before, label + ' sends ' + request)
        if not check(c and c['fullscreen'] == c['fullscreenClient'] == expected, label + ' changes both window modes', c):
            return
        check(all(a > b for a, b in zip(c['size'], normal['size'])) if expected else
              (c['at'], c['size']) == (normal['at'], normal['size']), label + ' has expected geometry', c)
        # Wait for the client to draw the new frame before clicking again.
        frame = (0, 0, *c['size']) if expected else normal_frame
        geometry = wait_for(fixture.geometry, lambda box: box == frame)
        check(geometry == frame, label + ' draws the expected client frame', (geometry, frame))
        if mode.startswith('gtk'):
            check(fixture.command('controls', event='controls')['maximized'] == bool(expected), label + ' updates GTK state')
        states = configure_states(fixture)[count:]
        check(states and all((MAXIMIZED in s) == expected and s.isdisjoint(TILED) for s in states),
              label + ' receives matching xdg_toplevel state', states)


def run_toolkit(nested, pointer, events, mode, fixtures):
    fixture = Fixture(nested, mode)
    fixtures.append(fixture)
    try:
        c = wait_for(fixture.client, timeout=15 if mode == 'chrome' else 5)
        if not check(c is not None, mode + ': mapped native Wayland window', fixture.protocol()[-1200:]):
            return
        fixture.address = c['address']
        check(not c['xwayland'], mode + ': native Wayland')
        expected_tag = mode in ('gtk4', 'gtk3-headerbar', 'chrome')
        c = wait_for(fixture.client, lambda c: c and ('wayland-csd' in tags(c)) == expected_tag)
        check(('wayland-csd' in tags(c)) == expected_tag, mode + ': expected CSD tag=' + str(expected_tag), c['tags'])
        bar_hidden, evidence = effective_no_bar(nested, fixture)
        decorations = json.loads(nested.ctl('-j', 'decorations', 'address:' + fixture.address))
        check(any(d['decorationName'] == 'Hyprbar' for d in decorations), mode + ': real Hyprbar decoration attached')
        check(bar_hidden == expected_tag,
              mode + ': config gives the tag a no_bar rule=' + str(expected_tag) + ' (rule check, not the drawn bar)', evidence)
        check('omarchy-titlebar' in tags(c) and c['floating'], mode + ': floating titlebar rule applies', c)
        protocol = fixture.protocol()
        modes = re.findall(r'(?:zxdg_toplevel_decoration_v1|org_kde_kwin_server_decoration)[#@]\d+\.request_mode\((\d+)\)', protocol)
        # xdg uses set_mode, KDE uses request_mode. Keep evidence readable.
        modes += re.findall(r'zxdg_toplevel_decoration_v1[#@]\d+\.set_mode\((\d+)\)', protocol)
        print('INFO ' + mode + ': decoration mode requests=' + repr(modes), flush=True)
        # The last mode the window was told must match its bar: client-side
        # with the bar hidden, server-side with it (1 client, 2 server).
        told = re.findall(DECORATION_TOLD, protocol)
        if told:
            check(told[-1] == ('1' if expected_tag else '2'), mode + ': last decoration mode told matches the bar', told)
            time.sleep(1)
            check(len(decoration_events(fixture)) == len(decoration_events(fixture, protocol)),
                  mode + ': decoration mode settles (no new events for 1 s)', told)
        if mode.startswith('gtk'):
            report = fixture.command('controls', event='controls')
            print('INFO ' + mode + ': controls=' + json.dumps(report), flush=True)
            # Let any previous pointer authorization expire before a negative.
            focus(nested, fixture)
            time.sleep(1.15)
            before, lua_before = events.count(fixture.address), lua_count(nested, fixture.address)
            requests = fixture.request_count('set_minimized')
            fixture.command('minimize')
            time.sleep(.65)
            c = fixture.client()
            check(fixture.request_count('set_minimized') > requests, mode + ': negative control sent protocol request')
            check(c['workspace']['id'] == 1 and events.count(fixture.address) == before and lua_count(nested, fixture.address) == lua_before,
                  mode + ': no-click minimize ignored (workspace, socket2, Lua)', c)
        if not expected_tag:
            states = configure_states(fixture)
            check(states and MAXIMIZED in states[-1] and TILED <= states[-1],
                  mode + ': server frame retains Hyprland configure states', states)
            return
        minimize_available = mode == 'chrome' or any(b['kind'] == 'minimize' and b['sensitive'] for b in report['buttons'])
        if mode != 'chrome':
            check(minimize_available, mode + ': own minimize button is mapped and enabled', report)
        for cycle in ((1, 2) if minimize_available else ()):
            restore(nested, fixture)
            before, lua_before = events.count(fixture.address), lua_count(nested, fixture.address)
            requests = fixture.request_count('set_minimized')
            click(pointer, fixture.button_point('minimize'))
            c = wait_for(fixture.client, lambda c: c and c['workspace']['name'] == 'special:minimized')
            check(fixture.request_count('set_minimized') > requests, f'{mode}: click {cycle} sends set_minimized')
            check(c['workspace']['name'] == 'special:minimized' and 'omarchy-minimized-from-1' in tags(c),
                  f'{mode}: minimize {cycle} routes to dock workspace with origin tag', c)
            time.sleep(.2)
            check(events.count(fixture.address) == before + 1 and lua_count(nested, fixture.address) == lua_before + 1,
                  f'{mode}: minimize {cycle} announces once through socket2 and Lua',
                  [events.count(fixture.address) - before, lua_count(nested, fixture.address) - lua_before])
            c = restore(nested, fixture)
            check(c['workspace']['id'] == 1 and c.get('focusHistoryID') == 0, f'{mode}: dock-style restore {cycle} returns and focuses')
        if mode == 'gtk4':
            # Two requests in one stdin handler arrive before the async dock
            # script changes focus: this tests click consumption, rather than
            # relying on focus loss to reject a second request.
            c = fixture.client()
            x, y = c['at']
            gx, gy, _, _ = fixture.geometry()
            offset = len(fixture.protocol())
            pointer.path((x + 300, y + 200), (x + 320, y + 210))
            motions = re.findall(r'wl_pointer[#@]\d+\.motion\(\d+, ([\d.]+), ([\d.]+)\)', fixture.protocol()[offset:])
            check(motions and tuple(map(float, motions[-1])) == (320 + gx, 210 + gy),
                  'gtk4: held pointer stays in surface coordinates', motions)
            before, lua_before = events.count(fixture.address), lua_count(nested, fixture.address)
            requests = fixture.request_count('set_minimized')
            fixture.command('minimize-twice')
            c = wait_for(fixture.client, lambda c: c and c['workspace']['name'] == 'special:minimized')
            time.sleep(.2)
            check(fixture.request_count('set_minimized') == requests + 2, 'gtk4: duplicate control sends two minimize requests')
            check(c['workspace']['name'] == 'special:minimized' and events.count(fixture.address) == before + 1 and
                  lua_count(nested, fixture.address) == lua_before + 1, 'gtk4: two requests for one click announce one minimize')
            restore(nested, fixture)
        maximize_cycle(fixture, pointer)
        if mode == 'gtk4':
            time.sleep(1.15)
            requests = fixture.request_count('set_maximized')
            count = len(configure_states(fixture))
            fixture.command('maximize')
            replies = wait_for(lambda: configure_states(fixture)[count:])
            check(fixture.request_count('set_maximized') > requests and replies and MAXIMIZED not in replies[-1]
                  and fixture.client()['fullscreen'] == 0, 'gtk4: no-click maximize stays suppressed and gets a configure')
    except Exception as error:
        check(False, mode + ': fixture/check execution', repr(error))
    finally:
        fixture.close()


DECORATION_TOLD = r'(?:zxdg_toplevel_decoration_v1[#@]\d+\.configure|org_kde_kwin_server_decoration[#@]\d+\.mode)\((\d+)\)'


def decoration_events(fixture, protocol=None):
    return re.findall(r'(?:zxdg_toplevel_decoration_v1|org_kde_kwin_server_decoration)[#@]\d+\.\w+\(\d+\)',
                      fixture.protocol() if protocol is None else protocol)


def run_decoration_lifecycle(nested, pointer, fixtures):
    """A window with a decoration object (GTK3 header bar, KDE protocol): unload
    tells it Hyprland's server side again and untags it; load tells it client
    side and tags it."""
    # Close must be inside the visible frame even at the minimum height.
    nested.eval('hl.window_rule({ match = { class = "^xcsd.fixture.gtk3-headerbar$" }, size = "800 110" })')
    fixture = Fixture(nested, 'gtk3-headerbar')
    fixtures.append(fixture)
    client = wait_for(fixture.client)
    if not check(client, 'decoration lifecycle: gtk3-headerbar window mapped'):
        return
    fixture.address = client['address']

    def state():
        told = re.findall(DECORATION_TOLD, fixture.protocol())
        return 'wayland-csd' in tags(fixture.client() or {}), told[-1] if told else None

    check(wait_for(state, lambda v: v == (True, '1')) == (True, '1'), 'decoration lifecycle: loaded: tagged, told client side')

    def check_short_frame(phase):
        def fits(box):
            x, _, width, height = box
            return x > 0 and width == 800 and height == 110

        box = wait_for(fixture.geometry, fits)
        report = fixture.command('controls', event='controls')
        close = next(b['rect'] for b in report['buttons'] if b['kind'] == 'close')
        x, y, width, height = close
        x -= box[0]
        y -= box[1]
        c = fixture.client()
        check(c['floating'] and c['size'] == [800, 110] and fits(box)
              and 0 <= x < x + width <= 800 and 0 <= y < y + height <= 110,
              'short GTK3 window: frame width and Close fit after ' + phase, (c['size'], box, close))

    check_short_frame('map')
    nested.eval('hl.dispatch(hl.dsp.window.fullscreen({ mode = "maximized", action = "set" }))')
    large = wait_for(fixture.geometry, lambda box: box[2] > 800)
    check(large[2] > 800, 'short GTK3 window: client drew maximized frame before restore', large)
    nested.eval('hl.dispatch(hl.dsp.window.fullscreen({ mode = "maximized", action = "unset" }))')
    check_short_frame('restore')
    nested.plugin('unload', PLUGIN)
    after = wait_for(state, lambda v: v == (False, '2'))
    check(after == (False, '2'), 'decoration lifecycle: unload untags, tells server side', after)
    nested.plugin('load', PLUGIN)
    after = wait_for(state, lambda v: v == (True, '1'))
    check(after == (True, '1'), 'decoration lifecycle: load tags, tells client side', after)
    wait_for(fixture.geometry, lambda box: box[0] > 0)
    click(pointer, fixture.button_point('close'))
    check(wait_for(fixture.client, lambda c: c is None) is None, 'short GTK3 window: Close responds inside the frame')


def advance_map(fixture):
    fixture.proc.stdin.write('\n')
    fixture.proc.stdin.flush()


def check_pixels(nested, fixture, client, own):
    # An opaque red margin surrounds the green xdg frame. The untagged
    # control retains stock sampling, starting in the red margin.
    x, y = client['at']

    def sample():
        image = subprocess.check_output(['grim', '-t', 'ppm', '-g', f'{x-8},{y-8} 816x576', '-'],
                                        env={**nested.env, 'WAYLAND_DISPLAY': nested.wayland}, timeout=3)
        raw = image.split(b'\n', 3)[-1]
        assert len(raw) == 816 * 576 * 3, image[:50]

        def pixel(i, j):
            n = ((j + 8) * 816 + (i + 8)) * 3
            return raw[n:n+3].hex()

        return [pixel(i, j) for i, j in ((10, 10), (785, 545), (785, 10), (10, 545), (-6, 200), (805, 200))]

    red, green, blue = 'ff0000', '00ff00', '0000ff'
    expected = [green] * 4 if own else [red, green, red, red]
    before = wait_for(sample, lambda colors: colors[:4] == expected)
    check(before[:4] == expected and red not in before[4:], fixture.mode + ': frame sampling and clipping', before)
    if own:
        advance_map(fixture)
        after = wait_for(sample, lambda colors: colors[1] == blue)
        # Screen capture can force a full repaint. Independently check the
        # compositor invalidated the correct area on the partial commit.
        damage = f'Damage: Surface (extents): xy: {x + 780}, {y + 540} wh: 10, 10'
        check(after[:4] == [green, blue, green, green] and wait_for(lambda: damage in nested.ctl('rollinglog')),
              'xdg-client: right-edge repaint lands in the damaged region', (after, damage))


def check_overlap(nested, neighbour, front):
    # Both buffers declare full opacity. The front window's clipped 32px
    # margin must still let the neighbour draw and repaint underneath.
    x, y = front.client()['at']

    def sample():
        image = subprocess.check_output(['grim', '-t', 'ppm', '-g', f'{x-15},{y+205} 1x1', '-'],
                                        env={**nested.env, 'WAYLAND_DISPLAY': nested.wayland}, timeout=3)
        return image[-3:].hex()

    before = sample()
    advance_map(neighbour)
    after = wait_for(sample, lambda color: color == '0000ff')
    check((before, after) == ('00ff00', '0000ff'), 'xdg-client: clipped margin preserves neighbour repaint',
          (before, after, neighbour.client()['at'], [x, y]))


def check_subsurface_damage(nested, fixture):
    # A screencopy can force a full repaint. Check each new damage record
    # directly, including Hyprland's four-pixel expansion on every edge.
    x, y = fixture.client()['at']

    def step(event):
        advance_map(fixture)
        if fixture.messages.get(timeout=3)['event'] != event:
            raise RuntimeError('unexpected child commit during ' + event)
        return nested.ctl('rollinglog')

    old = f'Damage: Box: xy: {x+96}, {y+96} wh: 28, 28'
    new = f'Damage: Box: xy: {x+196}, {y+196} wh: 28, 28'
    surface = f'Damage: Surface (extents): xy: {x+100}, {y+100} wh: 20, 20'
    mapped = step('map')
    moved = step('move')
    check(surface in mapped and moved.count(old) > mapped.count(old) and moved.count(new) > mapped.count(new),
          'xdg-client: moving child damages old and new frame positions')
    check(step('unmap').count(new) > moved.count(new), 'xdg-client: unmap damages last child position')


def run_map_lifecycle(nested, fixtures):
    """Load after the initial configure; check the very first mapped frame."""
    protocols = Path(subprocess.check_output(['pkg-config', '--variable=pkgdatadir', 'wayland-protocols'], text=True).strip())
    sources = []
    for name, xml in [('xdg-shell', 'stable/xdg-shell/xdg-shell.xml'),
                      ('xdg-decoration', 'unstable/xdg-decoration/xdg-decoration-unstable-v1.xml')]:
        source = nested.runtime / (name + '.c')
        subprocess.run(['wayland-scanner', 'client-header', protocols / xml, source.with_suffix('.h')], check=True)
        subprocess.run(['wayland-scanner', 'private-code', protocols / xml, source], check=True)
        sources.append(source)
    subprocess.run(['cc', '-I', nested.runtime, ROOT / 'tests/wayland-map.c', *sources,
                    '-lwayland-client', '-o', nested.runtime / 'wayland-map'], check=True)

    nested.plugin('unload', PLUGIN)
    # Blur can disable pass simplification and mask incorrect occlusion.
    nested.eval('hl.config({ decoration = { blur = { enabled = false }, shadow = { enabled = false }, rounding = 0 } })')
    clients = []
    for mode in ('xdg-server', 'xdg-client'):
        fixture = Fixture(nested, mode)
        clients.append(fixture)
        fixtures.append(fixture)
        if not wait_for(lambda: '.ack_configure(' in fixture.protocol()):
            raise RuntimeError(fixture.mode + ': missing initial configure: ' + fixture.protocol()[-500:])
    nested.plugin('load', PLUGIN)
    for fixture in clients:
        advance_map(fixture)
        c = wait_for(fixture.client)
        if not c:
            raise RuntimeError(fixture.mode + ': did not map: ' + fixture.protocol()[-500:])
        # Count only pre-attach toplevel configures. Reload itself can also
        # schedule a surface configure to advertise the minimize capability.
        protocol = wait_for(fixture.protocol, lambda p: '.ack_configure(' in p.partition('.attach(')[2])
        before, _, mapped = protocol.partition('.attach(')
        count = len(re.findall(r'xdg_toplevel[#@]\d+\.configure\(', before))
        states = configure_states(fixture)[count:]
        first, ack, _ = mapped.partition('.ack_configure(')
        told = re.findall(DECORATION_TOLD, before + first)
        own = fixture.mode == 'xdg-client'
        expected = set() if own else TILED | {MAXIMIZED}
        check(ack and c['floating'] and ('wayland-csd' in tags(c)) == own
              and told and told[-1] == ('1' if own else '2')
              and states and states[0] & (TILED | {MAXIMIZED}) == expected,
              fixture.mode + ': first mapped frame after load has matching tag, mode and states', (c['tags'], told, states))
        check_pixels(nested, fixture, c, own)
    neighbour, front = clients
    check_overlap(nested, neighbour, front)
    check_subsurface_damage(nested, front)
    front.close()
    neighbour.close()


def check_saved_size(nested, fixtures):
    # Supply the previous GTK default size at each relaunch. A compositor
    # size rule would hide a cumulative loss of shadow margins.
    nested.eval('hl.window_rule({ name = "fixture-size", enabled = false })')
    size = [800, 560]
    for launch in range(6):
        fixture = Fixture(nested, 'gtk4', size)
        fixtures.append(fixture)
        fixture.address = wait_for(fixture.client)['address']
        time.sleep(.3)
        size = fixture.command('controls', event='controls')['saved_size']
        c = fixture.client()
        check(c['size'] == size == [800, 560] and list(fixture.geometry()[2:]) == size,
              f'GTK4 launch {launch + 1}: saved size, client and layout agree', (size, c['size'], fixture.geometry()))
        fixture.command('quit')
        fixture.proc.wait(3)
        fixture.close()
    nested.eval('hl.window_rule({ name = "fixture-size", enabled = true })')


def check_readd(nested, fixture, normal, frame):
    nested.eval('hl.dispatch(hl.dsp.window.move({ workspace = "2", follow = true }))')
    if not check(fixture.client()['workspace']['id'] == 2, 'lifecycle: moved to second workspace'):
        return
    c = restore(nested, fixture)
    check(c['workspace']['id'] == 1 and (c['at'], c['size'], fixture.geometry()) == (normal['at'], normal['size'], frame),
          'workspace round trip preserves floating rectangle and client frame', (c['at'], c['size'], fixture.geometry()))
    fixture.command('child')
    for cycle in range(1, 4):
        if cycle > 1:
            nested.eval('hl.dispatch(hl.dsp.window.toggle_swallow())')
        hidden = wait_for(fixture.client, lambda c: c['hidden'])
        if not check(hidden['hidden'], f'swallow {cycle}: parent hidden'):
            return
        nested.eval('hl.dispatch(hl.dsp.window.toggle_swallow())')
        time.sleep(.2)  # allow the unsuspend configure and its response to settle
        c = fixture.client()
        box = fixture.geometry()
        check(c['floating'] and not c['hidden'] and (c['at'], c['size'], box) == (normal['at'], normal['size'], frame),
              f'swallow {cycle}: reveal preserves floating rectangle and client frame', (c['at'], c['size'], box))

    # Hidden windows can miss both rule and fullscreen notifications. The
    # client must agree with the controller once the window is visible again.
    nested.eval('hl.dispatch(hl.dsp.window.toggle_swallow())')
    if not fixture.client()['hidden']:
        raise RuntimeError('parent not swallowed before client-only change')
    nested.eval('hl.dispatch(hl.dsp.window.fullscreen_state({ internal = 0, client = 1, window = "address:%s" }))' % fixture.address)
    c = fixture.client()
    if not check(c['hidden'] and c['fullscreen'] == 0 and c['fullscreenClient'] == 1,
                 'swallow: compositor changed client mode while hidden', c):
        return
    count = len(configure_states(fixture))
    nested.eval('hl.dispatch(hl.dsp.window.toggle_swallow())')
    box = wait_for(fixture.geometry, lambda b: b == (0, 0, *normal['size']))
    c = fixture.client()
    states = configure_states(fixture)[count:]
    check(not c['hidden'] and c['fullscreen'] == 0 and c['fullscreenClient'] == 1
          and states and MAXIMIZED in states[-1] and fixture.command('controls', event='controls')['maximized']
          and (c['at'], c['size'], box) == (normal['at'], normal['size'], (0, 0, *normal['size'])),
          'swallow: reveal reconciles client-only maximize and frame size', (c['at'], c['size'], box, states))


def check_failed_load(nested, fixture):
    # Exercise the real loader after one valid hook, before any window sweep.
    build = nested.runtime / 'mismatch'
    build.mkdir()
    for source in [ROOT / 'Makefile', ROOT / 'main.cpp', *ROOT.glob('*.hpp')]:
        shutil.copy(source, build)
    with (build / 'hook-signatures.hpp').open('a') as header:
        header.write('\n#undef SIG_READ_PROP\n#define SIG_READ_PROP "CXWM::readProp(int)"\n')
    subprocess.run(['make', '-s', '-C', build], check=True)

    def snapshot():
        c = fixture.client()
        # A capabilities change can send only xdg_surface.configure. The
        # toplevel state logger alone cannot detect that disturbance.
        protocol = fixture.protocol()
        return (len(re.findall(r'xdg_surface[#@]\d+\.configure\(', protocol)),
                protocol.count('.wm_capabilities('), c['at'], c['size'], tags(c),
                fixture.geometry(), fixture.command('controls', event='controls')['maximized'])

    before = snapshot()
    error = nested.ctl('plugin', 'load', str(build / 'hypr-xcsd.so'))
    check('Hyprland no longer has CXWM::readProp(int)' in error,
          'failed load: incompatible hook signature rejected', error)
    time.sleep(.3)  # allow idle configures and the resulting GTK commit
    after = snapshot()
    check(after == before, 'failed load: no configure or frame change on an untouched GTK window', (before, after))


def run_lifecycle(nested, fixtures):
    """Unload withdraws the tag and the minimize capability; load gives both
    to windows already open (the load sweep, with a new configure)."""
    # The default layout centres a re-added target. Start centred so we can
    # compare the whole rectangle across tiling, workspace moves and swallow.
    nested.eval('hl.window_rule({ match = { class = "^xcsd.fixture.gtk4$" }, center = true })')
    fixture = Fixture(nested, 'gtk4')
    fixtures.append(fixture)
    client = wait_for(fixture.client)
    if not check(client, 'lifecycle: gtk4 window mapped'):
        return
    fixture.address = client['address']

    def state():
        c = fixture.client() or {}
        buttons = fixture.command('controls', event='controls')['buttons']
        enabled = any(b['kind'] == 'minimize' and b['sensitive'] for b in buttons)
        states = configure_states(fixture)
        return 'wayland-csd' in tags(c), enabled, states[-1] & (TILED | {MAXIMIZED}) if states else None

    loaded, stock = (True, True, set()), (False, False, TILED | {MAXIMIZED})
    check(wait_for(state, lambda v: v == loaded) == loaded, 'lifecycle: tagged, minimize enabled, floating state')
    nested.plugin('unload', PLUGIN)
    after = wait_for(state, lambda v: v == stock)
    check(after == stock, 'lifecycle: unload removes tag, disables minimize and restores stock states', after)
    check_failed_load(nested, fixture)
    nested.plugin('load', PLUGIN)
    after = wait_for(state, lambda v: v == loaded)
    check(after == loaded, 'lifecycle: load restores tag, minimize and floating state on open window', after)

    def full_frame(box):
        x, y, width, height = box
        return x > 0 and y > 0 and [width, height] == client['size']

    normal_frame = wait_for(fixture.geometry, full_frame)
    if not check(full_frame(normal_frame), 'lifecycle: shadowed frame before layout changes', normal_frame):
        return

    # External layout changes have no client request for the plugin to answer.
    for action, internal, expected in [
        ('fullscreen({ mode = "maximized", action = "set" })', 1, {MAXIMIZED}),
        ('fullscreen({ mode = "maximized", action = "unset" })', 0, set()),
        ('float({ action = "unset" })', 0, TILED), ('float({ action = "set" })', 0, set()),
        ('fullscreen_state({ internal = 0, client = 1 })', 0, {MAXIMIZED}),
        ('fullscreen_state({ internal = 0, client = 0 })', 0, set()),
        ('fullscreen_state({ internal = 0, client = 2 })', 0, {FULLSCREEN}),
        ('fullscreen_state({ internal = 0, client = 0 })', 0, set()),
    ]:
        count = len(configure_states(fixture))
        nested.eval('hl.dispatch(hl.dsp.window.' + action + ')')
        maximized = MAXIMIZED in expected

        def frame():
            states = configure_states(fixture)[count:]
            return (states[-1] & (TILED | {MAXIMIZED, FULLSCREEN}) if states else None,
                    fixture.command('controls', event='controls')['maximized'])

        after = wait_for(frame, lambda v: v == (expected, maximized))
        c = fixture.client()
        check(after == (expected, maximized) and c['floating'] == (expected != TILED)
              and c['fullscreen'] == internal and c['fullscreenClient'] == (2 if FULLSCREEN in expected else int(maximized)),
              'lifecycle: frame follows compositor ' + action, (c['fullscreen'], c['fullscreenClient'], after))
        if internal == 0 and expected != TILED:
            want = (0, 0, *client['size']) if expected else normal_frame
            box = wait_for(fixture.geometry, lambda b: b == want)
            check((c['at'], c['size'], box) == (client['at'], client['size'], want),
                  'lifecycle: floating rectangle and client geometry after ' + action, (c['at'], c['size'], box))
        if internal == 0 and maximized:
            count = len(configure_states(fixture))
            nested.eval('''_updates = 0
                hl.on("window.update_rules", function(w) if w.address == "%s" then _updates = _updates + 1 end end)
                for i = 1, 100 do hl.dispatch(hl.dsp.window.tag({ tag = "test-update" })) end''' % fixture.address)
            updates = nested.value('_updates')
            extra = len(configure_states(fixture)) - count
            check(updates == '100' and extra == 0, 'lifecycle: 100 unrelated rule updates send no configures', (updates, extra))

    check_readd(nested, fixture, client, normal_frame)
    fixture.close()
    check_saved_size(nested, fixtures)

    # A nearby minimum can mask lost margins by clamping the next layout.
    nested.eval('hl.window_rule({ match = { class = "^xcsd.fixture.gtk4$" }, size = "827 579", min_size = "815 570" })')
    fixture = Fixture(nested, 'gtk4')
    fixtures.append(fixture)
    c = wait_for(fixture.client)
    fixture.address = c['address']
    box = wait_for(fixture.geometry, lambda b: b[2:] == (827, 579))
    fixture.command('child')
    if check(wait_for(fixture.client, lambda c: c['hidden'])['hidden'], 'minimum size: parent swallowed'):
        nested.eval('hl.dispatch(hl.dsp.window.toggle_swallow())')
        time.sleep(.25)
        c = fixture.client()
        check(not c['hidden'] and c['size'] == [827, 579] and fixture.geometry() == box and box[2:] == (827, 579),
              'minimum size: reveal keeps the requested size above the minimum', (c['size'], box, fixture.geometry()))
    fixture.close()


def main():
    for path in (HARNESS, PLUGIN, TITLEBARS):
        if not path.exists():
            raise SystemExit('missing prerequisite: ' + str(path))
    spec = importlib.util.spec_from_file_location('xcsd_nested_drag', HARNESS)
    drag = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(drag)
    drag.VPTR = Path(os.environ.get('XCSD_VPTR', HARNESS.with_name('vptr')))
    if not drag.VPTR.exists():
        raise SystemExit('build the nested harness vptr first: ' + str(drag.VPTR))
    if subprocess.run(['pgrep', '-x', 'hyprlock'], capture_output=True).returncode == 0:
        raise SystemExit('desktop is locked; refusing GUI test')
    host, display = drag.host_env()
    if json.loads(drag.host_ctl(host, '-j', 'locked'))['locked']:
        raise SystemExit('desktop is locked; refusing GUI test')
    before = drag.host_snapshot(host)
    nested = pointer = events = None
    fixtures = []
    modes = os.environ.get('XCSD_WAYLAND_MODES', 'gtk4,gtk3-headerbar,gtk3-plain,foot,chrome').split(',')
    if any(mode not in ('gtk4', 'gtk3-headerbar', 'gtk3-plain', 'foot', 'chrome') for mode in modes):
        raise SystemExit('unknown XCSD_WAYLAND_MODES')

    class Nested(drag.Nested):
        def start(self, env):
            settings = self.home / '.config/omarchy/shell.json'
            settings.parent.mkdir(parents=True)
            settings.write_text('{"dock":{"visibility":"always"}}\n')
            keyfile = self.home / '.config/glib-2.0/settings/keyfile'
            keyfile.parent.mkdir(parents=True)
            keyfile.write_text("[org/gnome/desktop/wm/preferences]\nbutton-layout=':minimize,maximize,close'\n")
            self.configures = self.runtime / 'configures.log'
            logger = self.runtime / 'configures.so'
            subprocess.run(['cc', '-shared', '-fPIC', str(ROOT / 'tests/wayland-configures.c'),
                            '-lwayland-server', '-ldl', '-o', str(logger)], check=True)
            super().start({**env, 'OMARCHY_PATH': '/usr/share/omarchy', 'LD_PRELOAD': str(logger),
                           'GSETTINGS_BACKEND': 'keyfile',
                           'XCSD_CONFIGURES': str(self.configures)})

    with tempfile.TemporaryDirectory(prefix='xcsd-wayland-') as tmp:
        drag.HERE = Path(tmp)
        (drag.HERE / 'hyprland.lua').write_text(config())
        rule_enabled = False
        try:
            # Same temporary hiding rule and cleanup as drag.host_rule. The
            # nested output itself needs frame callbacks while hidden, too:
            # otherwise a visible client inside it can stall on an old size.
            rule = ('hl.window_rule({ name = "%s", match = { class = "^aquamarine$" }, '
                    'workspace = "special:edgesnap-test silent", no_initial_focus = true, '
                    'render_unfocused = true, float = true, size = "%d %d" })' % (drag.RULE, drag.W, drag.H))
            result = drag.host_ctl(host, 'eval', rule).strip()
            if result != 'ok':
                raise RuntimeError('host rule: ' + result)
            rule_enabled = True
            nested = Nested(host, display)
            errors = nested.ctl('configerrors').strip()
            if not check(errors in ('', 'ok'), 'nested config has no errors', errors):
                return 1
            check(nested.value('os.getenv("HYPRLAND_INSTANCE_SIGNATURE")') == nested.env['HYPRLAND_INSTANCE_SIGNATURE'],
                  'compositor child commands inherit nested instance signature')
            nested.plugin('load', PLUGIN)
            pointer, events = drag.Pointer(nested), Events(nested)
            for mode in modes:
                executable = {'foot': 'foot', 'chrome': 'google-chrome-stable'}.get(mode)
                if executable and not shutil.which(executable):
                    print('SKIP ' + mode + ': optional executable unavailable', flush=True)
                    continue
                run_toolkit(nested, pointer, events, mode, fixtures)
            if 'gtk4' in modes:
                run_lifecycle(nested, fixtures)
            if 'gtk3-headerbar' in modes:
                run_decoration_lifecycle(nested, pointer, fixtures)
            run_map_lifecycle(nested, fixtures)
        except BaseException as error:
            check(False, 'nested test execution', repr(error))
        finally:
            if nested:
                destination = os.environ.get('XCSD_WAYLAND_LOG_DIR')
                if destination:
                    try:
                        logs = Path(destination)
                        logs.mkdir(parents=True, exist_ok=True)
                        for log in [nested.configures, nested.runtime / 'stdout.log', *nested.runtime.glob('*.protocol.log'), *nested.runtime.glob('hypr/*/hyprland.log')]:
                            if log.exists():
                                shutil.copy(log, logs / log.name)
                    except Exception as error:
                        check(False, 'copy private diagnostic logs', repr(error))
            # One failed cleanup must not prevent removal of the host rule
            # or the final preservation check.
            cleanups = []
            if events:
                cleanups.append(('event socket', events.socket.close))
            if pointer:
                cleanups.append(('virtual pointer', pointer.close))
            if nested:
                cleanups.append(('nested compositor', nested.close))
            if rule_enabled:
                cleanups.append(('host hiding rule', lambda: drag.host_rule(host, False)))
            for label, close in cleanups:
                try:
                    close()
                except Exception as error:
                    check(False, 'cleanup ' + label, repr(error))
            try:
                check(before == drag.host_snapshot(host), 'host focus, cursor, window geometry and workspaces unchanged')
            except Exception as error:
                check(False, 'read final host snapshot', repr(error))
            passed = sum(r['passed'] for r in RESULTS)
            print(json.dumps({'passed': passed, 'failed': len(RESULTS) - passed, 'checks': len(RESULTS)}), flush=True)
    return int(any(not r['passed'] for r in RESULTS))


if __name__ == '__main__':
    sys.exit(main())
