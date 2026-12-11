#!/usr/bin/env python3
"""Native Wayland CSD end-to-end checks in a hidden, disposable Hyprland.

    make && python3 tests/wayland-csd.py

Uses the sibling hypr-edgesnap nested harness and its prebuilt vptr. Override
them with XCSD_NESTED_HARNESS / XCSD_VPTR; HYPR_XCSD_SO selects the plugin.
XCSD_WAYLAND_MODES selects a comma-separated subset of toolkits. Installed
foot and Chrome are tested by default; missing optional clients are SKIP.
XCSD_WAYLAND_LOG_DIR copies private nested/fixture logs before cleanup.

No screenshots, host input, hyprpm, host settings or theme changes. The
only host mutation is the harness's temporary rule hiding its nested output.
The no_bar rule registered for each tag is checked, not the drawn bar;
the Hyprbar decoration being attached is checked separately. GTK coordinates
come from the mapped widget tree, corrected by xdg window geometry; Chrome's
controls use its default Linux frame geometry, with protocol-request evidence
required to distinguish a missed button from a compositor failure.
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
  misc = { disable_hyprland_logo = true, disable_splash_rendering = true, render_unfocused_fps = 60 },
  animations = { enabled = false }, xwayland = { enabled = false },
  debug = { disable_logs = false } })
hl.monitor({ output = "", mode = "2560x1080", position = "0x0", scale = 1 })
hl.window_rule({ match = { class = ".*" }, float = true, size = "800 560", move = "700 220", render_unfocused = true })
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
    def __init__(self, nested, mode):
        self.nested, self.mode = nested, mode
        self.title = 'xcsd-wayland-' + mode
        self.messages = queue.Queue()
        self.logpath = nested.runtime / (mode + '.protocol.log')
        self.log = self.logpath.open('w')
        env = {**nested.env, 'WAYLAND_DISPLAY': nested.wayland, 'GDK_BACKEND': 'wayland',
               'WAYLAND_DEBUG': 'client', 'XDG_SESSION_TYPE': 'wayland', 'NO_AT_BRIDGE': '1',
               'GSETTINGS_BACKEND': 'keyfile', 'XDG_CONFIG_HOME': str(nested.home / '.config')}
        if mode.startswith('gtk'):
            command = [sys.executable, '-I', str(ROOT / 'tests/wayland-fixture.py'), mode, self.title]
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
            # Chrome's default Linux frame: three 32px buttons at top right.
            return c['at'][0] + c['size'][0] - 80, c['at'][1] + 18
        report = self.command('controls', event='controls')
        button = next((b for b in report['buttons'] if b['kind'] == kind and b['sensitive'] and b['rect']), None)
        if not button:
            raise RuntimeError(f'no mapped {kind} control: {report}')
        geometries = re.findall(r'xdg_surface[#@]\d+\.set_window_geometry\((-?\d+), (-?\d+), (\d+), (\d+)\)', self.protocol())
        if not geometries:
            raise RuntimeError('no xdg_surface.set_window_geometry in fixture protocol trace')
        gx, gy, _, _ = map(int, geometries[-1])
        x, y, w, h = button['rect']
        # GTK4 Native transform maps native-surface coordinates to widget
        # coordinates; its inverse plus xdg geometry gives compositor coords.
        tx, ty = report['surface_transform'] or (0, 0)
        return round(c['at'][0] + x + w / 2 - tx - gx), round(c['at'][1] + y + h / 2 - ty - gy)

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


def run_toolkit(nested, pointer, events, mode, fixtures):
    fixture = Fixture(nested, mode)
    fixtures.append(fixture)
    try:
        c = wait_for(fixture.client, timeout=15 if mode == 'chrome' else 5)
        if not check(c is not None, mode + ': mapped native Wayland window', fixture.protocol()[-1200:]):
            return
        fixture.address = c['address']
        check(not c['xwayland'], mode + ': native Wayland')
        check(c['class'] == 'xcsd.fixture.' + mode, mode + ': fixture app id', c['class'])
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
            if expected_tag:
                check(any(b['kind'] == 'minimize' for b in report['buttons']), mode + ': own minimize button is mapped', report)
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
            return
        minimize_available = mode == 'chrome' or any(b['kind'] == 'minimize' and b['sensitive'] for b in report['buttons'])
        if mode != 'chrome':
            check(minimize_available, mode + ': own minimize button is enabled', 'toolkit reports minimize insensitive or absent')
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
            click(pointer, (c['at'][0] + c['size'][0] // 2, c['at'][1] + c['size'][1] // 2))
            before, lua_before = events.count(fixture.address), lua_count(nested, fixture.address)
            requests = fixture.request_count('set_minimized')
            fixture.command('minimize-twice')
            c = wait_for(fixture.client, lambda c: c and c['workspace']['name'] == 'special:minimized')
            time.sleep(.2)
            check(fixture.request_count('set_minimized') == requests + 2, 'gtk4: duplicate control sends two minimize requests')
            check(c['workspace']['name'] == 'special:minimized' and events.count(fixture.address) == before + 1 and
                  lua_count(nested, fixture.address) == lua_before + 1, 'gtk4: two requests for one click announce one minimize')
            restore(nested, fixture)
            normal_size = fixture.client()['size']
            for expected in (1, 0):
                previous = fixture.client()['fullscreen']
                before = fixture.request_count('set_maximized') + fixture.request_count('unset_maximized')
                click(pointer, fixture.button_point('maximize'))
                c = wait_for(fixture.client, lambda c: c and c['fullscreen'] == expected)
                check(fixture.request_count('set_maximized') + fixture.request_count('unset_maximized') > before,
                      'gtk4: own maximize/restore button sends protocol request')
                check(previous == 1 - expected and c['fullscreen'] == expected,
                      'gtk4: own button ' + ('maximizes' if expected else 'restores'), c)
                check((c['size'][0] > normal_size[0] and c['size'][1] > normal_size[1]) if expected else c['size'] == normal_size,
                      'gtk4: ' + ('maximized geometry grows' if expected else 'restore recovers window size'), c['size'])
            time.sleep(1.15)
            fixture.command('maximize')
            time.sleep(.3)
            check(fixture.client()['fullscreen'] == 0, 'gtk4: no-click maximize stays suppressed')
    except Exception as error:
        check(False, mode + ': fixture/check execution', repr(error))
    finally:
        fixture.close()


DECORATION_TOLD = r'(?:zxdg_toplevel_decoration_v1[#@]\d+\.configure|org_kde_kwin_server_decoration[#@]\d+\.mode)\((\d+)\)'


def decoration_events(fixture, protocol=None):
    return re.findall(r'(?:zxdg_toplevel_decoration_v1|org_kde_kwin_server_decoration)[#@]\d+\.\w+\(\d+\)',
                      fixture.protocol() if protocol is None else protocol)


def run_decoration_lifecycle(nested, fixtures):
    """A window with a decoration object (GTK3 header bar, KDE protocol): unload
    tells it Hyprland's server side again and untags it; load tells it client
    side and tags it."""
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
    nested.plugin('unload', PLUGIN)
    after = wait_for(state, lambda v: v == (False, '2'))
    check(after == (False, '2'), 'decoration lifecycle: unload untags, tells server side', after)
    nested.plugin('load', PLUGIN)
    after = wait_for(state, lambda v: v == (True, '1'))
    check(after == (True, '1'), 'decoration lifecycle: load tags, tells client side', after)


def run_lifecycle(nested, fixtures):
    """Unload withdraws the tag and the minimize capability; load gives both
    to windows already open (the load sweep, with a new configure)."""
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
        return 'wayland-csd' in tags(c), enabled

    check(wait_for(state, lambda v: v == (True, True)) == (True, True), 'lifecycle: tagged, minimize enabled while loaded')
    nested.plugin('unload', PLUGIN)
    after = wait_for(state, lambda v: v == (False, False))
    check(after == (False, False), 'lifecycle: unload removes tag and disables minimize', after)
    nested.plugin('load', PLUGIN)
    after = wait_for(state, lambda v: v == (True, True))
    check(after == (True, True), 'lifecycle: load tags the open window and enables minimize', after)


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
            super().start({**env, 'OMARCHY_PATH': '/usr/share/omarchy'})

    with tempfile.TemporaryDirectory(prefix='xcsd-wayland-') as tmp:
        drag.HERE = Path(tmp)
        (drag.HERE / 'hyprland.lua').write_text(config())
        rule_enabled = False
        try:
            drag.host_rule(host, True)
            rule_enabled = True
            nested = Nested(host, display)
            errors = nested.ctl('configerrors').strip()
            if not check(errors in ('', 'ok'), 'nested config has no errors', errors):
                return 1
            check(nested.value('os.getenv("HYPRLAND_INSTANCE_SIGNATURE")') == nested.env['HYPRLAND_INSTANCE_SIGNATURE'],
                  'compositor child commands inherit nested instance signature')
            check(nested.value('hl.plugin.hyprbars ~= nil') == 'true', 'real Omarchy titlebar plugin loaded')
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
                run_decoration_lifecycle(nested, fixtures)
        except BaseException as error:
            check(False, 'nested test execution', repr(error))
        finally:
            if nested:
                destination = os.environ.get('XCSD_WAYLAND_LOG_DIR')
                if destination:
                    try:
                        logs = Path(destination)
                        logs.mkdir(parents=True, exist_ok=True)
                        for log in [nested.runtime / 'stdout.log', *nested.runtime.glob('*.protocol.log'), *nested.runtime.glob('hypr/*/hyprland.log')]:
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
