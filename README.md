# hypr-xcsd

Lets X11 (XWayland) and native Wayland apps that draw their own title bar and window controls work properly on Hyprland, and gets rid of the duplicate title bar Omarchy adds to them.

Examples are many games, game launchers and stores, and GTK, Qt or Electron apps. On X11, these apps ask the window manager to move or resize them when you drag their title bar or edges (`_NET_WM_MOVERESIZE`); Hyprland lists that request as supported but ignores it, so nothing happens. hypr-xcsd hands the request to Hyprland's own interactive move and resize, so snapping, focus and drag release behave as they do with Super + drag. On both X11 and native Wayland, hypr-xcsd also restores the app's own minimize and maximize buttons where Hyprland drops or blocks them (Hyprland 0.57.2 records `xdg_toplevel.set_minimized` and then drops it, and Omarchy blocks maximize requests on every window).

On Omarchy's floating workspaces these apps also get a second, server-side title bar (Omarchy only hides its bar for Chromium browsers). hypr-xcsd tags any X11 window that asks the window manager not to decorate it (`_MOTIF_WM_HINTS`) as `x11-csd`, and any mapped native Wayland window that draws its own frame as `wayland-csd`. Two window rules hide Omarchy's bar for those tags, while windows that ask the desktop for decorations keep Omarchy's bar.

It works from the X11 and Wayland protocols alone: there's no list of app names. Windows that ask for server-side decorations (and X11 windows that send neither the move/resize request nor the no-decorations hint) keep Omarchy's bar and are otherwise left to Hyprland. Tiled X11 windows that send the request get Hyprland's normal tiled move and resize.

Tested on Hyprland 0.56.2 and 0.57.2 (Hyprland reorganised its window code in 0.57; `compat.hpp` covers both). The minimize button needs 0.57 and has been tested only in a nested 0.57.2 compositor. Requires a Lua Hyprland config (`hyprland.lua`): the plugin registers a Lua function and refuses to load under a legacy `hyprland.conf`.

## Install

With [hyprpm](https://wiki.hypr.land/Plugins/Using-Plugins/):

```sh
hyprpm update
hyprpm add https://github.com/LordMelkor/hypr-xcsd
hyprpm enable hypr-xcsd
hyprpm reload
```

hyprpm builds the plugin against your exact Hyprland and rebuilds it on `hyprpm update`. To load it at every login, your config must run `hyprpm reload` at startup; the Omarchy fragment below does this.

### Omarchy

To hide Omarchy's duplicate title bar, copy `xcsd.lua` to `~/.config/hypr/xcsd.lua`. Then load it after Omarchy's defaults in `~/.config/hypr/hyprland.lua`:

```lua
do
  local ok, err = pcall(require, "hypr.xcsd")
  if not ok then print("xcsd failed to load: " .. tostring(err)) end
end
```

`xcsd.lua`:
- lets hyprpm load plugins,
- runs `hyprpm reload` at login,
- adds the `x11-csd` and `wayland-csd` → `hyprbars:no_bar` window rules,
- routes every mapped window's `window.minimize` request (X11 and Wayland, including taskbar foreign-toplevel requests) to the dock (`omarchy-hyprland-window-minimize`, as Super + M),
- sets GTK's window-button layout to `:minimize,maximize,close` at every login.

Omarchy sets `org.gnome.desktop.wm.preferences button-layout` to `:` (no buttons) at first run, because its title bar sits over GTK header bars. With the bar hidden on self-framed windows, those windows need their own buttons, so `xcsd.lua` sets the layout at login: the one file carries the whole customization across Omarchy updates and reinstalls. Each window then shows one set of controls: the app's own on self-framed windows, Omarchy's bar on the rest. To undo, remove `xcsd.lua` and run `gsettings set org.gnome.desktop.wm.preferences button-layout ':'`.

It also calls the health check `hypr-xcsd-check`. Install it with `install -m 755 scripts/hypr-xcsd-check ~/.local/bin/`. It's optional: without it, delete that part of the line in `xcsd.lua`. The update hook below skips it when it isn't installed.

Omarchy's `omarchy update` doesn't run hyprpm. To rebuild the plugin automatically after Hyprland updates, install the post-update hook: `omarchy hook install post-update hooks/50-hyprpm`.

## Updates and safety

The plugin hooks two X11 functions and, on 0.57, six functions for Wayland rendering, pointer coordinates and damage. Their exact signatures are in `hook-signatures.hpp`. On startup it refuses to load if a required function is missing, ambiguous or has a different signature. In that case Hyprland keeps running normally, the app's own controls stay inert, and Super + drag still works.

To check whether a Hyprland binary still matches before you update:

```sh
scripts/check-hook-symbols /usr/bin/Hyprland
```

CI runs that check, plus a build and the tests, against the latest Hyprland in Arch's repositories on every push and weekly. That usually flags a breaking upstream change early, but not always before it reaches you: a release can land between weekly runs. CI also never loads the plugin or tests dragging.

hyprpm details worth knowing (as of hyprpm 0.56.2):
- **A failed build removes the previous working binary.** hyprpm keeps no last-good copy. Fix the source and run `hyprpm update` again.
- **New code reliably takes effect at the next login.** Unloading and reloading may keep the old code in memory (GCC builds of this plugin contain symbols that block unloading), so treat a fresh session as the point where an update applies.
- **The update hook preserves Omarchy's single password prompt.** hyprpm clears sudo's cached login (`sudo -k`) whenever it exits, which would end the login `omarchy update` keeps alive for its later steps. The hook runs hyprpm with a `sudo` wrapper, on PATH for that one call only, that drops just the `-k`/`-K` flags. Nothing system-wide changes.
- **A successful hyprpm exit doesn't prove the plugin loaded.** `hypr-xcsd-check` reports what is actually loaded: enabled, built for the running Hyprland, and present.

## Behaviour details

- **Starting a drag:** only while a mouse button is held. A drag never replaces one already in progress. Releasing the button ends it, as with any Hyprland drag. Hyprland keeps that release to end the drag, so it's forwarded to the app afterwards; otherwise the app would think the button is still held and ignore its next press. It is never sent at the start, because GTK cancels a move when it sees its button's release. Like Super + drag, the drag doesn't take pointer focus from the window. A cancel request only stops a drag started by the same window.
- **Keyboard move and resize:** EWMH directions 9 and 10 are ignored.
- **Maximize button:** Omarchy blocks maximize requests from every app (`suppress_event = "maximize"`) and puts a maximize button in its own title bar instead. On `x11-csd` and `wayland-csd` windows that bar is hidden, so hypr-xcsd honours the app's own request (`_NET_WM_STATE` maximized on X11; `xdg_toplevel.set_maximized` / `unset_maximized` on Wayland) when the rule applies, but only within a second of a pointer click on that window, and once per click. A maximize an app makes on its own, such as restoring its last state, stays blocked, and so does one made before the window appears. hypr-xcsd reports the compositor's client maximize mode to self-framed windows, including changes made with a key binding. For X11 apps that ignore that report and ask to maximize every time, a request to maximize an already maximized window restores it, and a request to unmaximize only ever restores. On native Wayland (0.57), set and unset are explicit. A repeated or refused request gets a configure with the actual state. Not covered: an app's own keyboard shortcut for maximize, a Maximize item in its popup menu (a separate window), and touch taps. Windows without those tags are left to Hyprland.
- **Wayland frame state (0.57)** follows Hyprland's fullscreen controller and layout. Hyprland normally sends all four tiled edges and forces maximized at map to discourage client decorations. On `wayland-csd` windows the plugin corrects those flags in Hyprland's pending configure. A floating window has no tiled edges. Its initial configure starts unmaximized, including on remap. If only the client mode changes while a window is hidden (for example, swallowed), the frame may update only when the window is shown again. Removing the tag or unloading restores Hyprland's flags.
- **Wayland frame geometry (0.57)** comes from the committed xdg window geometry. A client can draw shadows outside that rectangle. Hyprland 0.57.2 starts its crop and pointer hit tests at the surface origin, so the frame can shift and the right or bottom edge can disappear. For a tagged window with a frame inset in its main surface, the plugin aligns drawing, pointer input and repaint regions with the visible frame. Client shadows outside the rectangle are clipped. The plugin leaves configure sizes, minimum sizes and layout geometry to Hyprland. Frames that extend outside the main surface are left alone. Recheck these hooks when Hyprland changes how it handles xdg geometry.
- **Minimize button:** Hyprland drops X11 minimize requests (ICCCM `WM_CHANGE_STATE` with `IconicState`, what every toolkit's iconify sends) and records native Wayland `xdg_toplevel.set_minimized` requests and then drops them (`CWindow::onUpdateState` ignores `.minimized`). hypr-xcsd announces such a request as Hyprland's own minimize request (socket2 `minimized>>ADDRESS,1` and Lua `hl.on("window.minimize")`, as for a foreign-toplevel client) for `x11-csd` windows on X11 and for any mapped native Wayland window on Wayland, but only within a second of a pointer press on that window while it is focused, and once per click. That keeps out iconifies an app or game makes on its own, such as a fullscreen SDL game minimizing when it loses focus. What minimizing does is up to the config: `xcsd.lua` sends every mapped window's `window.minimize` request to the dock. Restoring is the dock's job. On X11, while the window waits on a special workspace that isn't shown, the app is told nothing, as after Super + M: apps told they are iconic may stop drawing (Chromium-based apps such as Steam then show a blank white frame), and the dock's preview of the parked window would show that frame. When the window is shown, moved, focused or untagged, the app is told it is iconic (`WM_STATE` and `_NET_WM_STATE_HIDDEN`), then normal once it has answered a `_NET_WM_PING` sent after that report (at most two seconds). An X11 request that doesn't end hidden (refused by the click check, or not hidden by the desktop within two seconds, for example with the dock off) is answered with iconic, then normal once the app has answered a `_NET_WM_PING` sent after it. Toolkits such as Qt mark themselves minimized when they ask and ignore every later minimize until they see that round trip; without it their button would stop working. If the plugin unloads (or a reload fails) before that X11 answer is complete, it leaves a `_HYPR_XCSD_MINIMIZE_UNFINISHED` property on the window, and the next load finishes the answer (as `hyprpm reload` and `hyprpm update` do). Not covered: an app's own keyboard shortcut for minimize, a Minimize item in its popup menu (a separate window), and touch taps (on X11 these are refused as above, so the button keeps working). X11 `WithdrawnState`, `NormalState` and `_NET_WM_STATE_HIDDEN` are left to Hyprland. Needs Hyprland 0.57 or later (0.56 has no minimize event).
- **The `x11-csd` tag** mirrors only a valid, explicit Motif "no decorations" hint. If the hint is absent, deleted, malformed or asks for decorations, Omarchy's bar comes back. Sending a move request doesn't change the decision. Windows are checked before they first appear, and windows already open are checked when the plugin loads. Unloading the plugin removes the tags.
- **The `wayland-csd` tag** marks every mapped native Wayland window that draws its own frame, decided from protocol objects rather than app names. If the window's `xdg_toplevel` has a `zxdg_toplevel_decoration_v1` object, it is tagged only when the client's most recent requested mode is `client_side`; else if its surface has an `org_kde_kwin_server_decoration` object (used by GTK3), it is tagged only when the most recent requested mode is `Client`; else (no decoration protocol at all, e.g. GTK4/libadwaita, which always draws its own header bar) it is tagged. Hyprland answers "server side" to every request, so the request is what shows whether the app draws its own frame; while loaded, hypr-xcsd then tells a tagged window "client side", so an app that follows the answer still draws its frame with the bar hidden. Unloading tells it "server side" again, which is exactly where Hyprland alone leaves it. The tag and the answer follow the window's commits: a client that changes its request mid-life and then waits for a configure before committing waits as it does without the plugin, because Hyprland's own reply schedules no `xdg_surface.configure` either. The decision is re-evaluated on surface commits, and unloading the plugin removes the tags. While loaded, hypr-xcsd also lists minimize in each Wayland window's `wm_capabilities` (Hyprland lists only fullscreen and maximize, and GTK4 disables its minimize button without it); unloading withdraws it.

Lua integrations can query `hl.plugin.xcsd.override_redirect(window.address)`
before correcting window placement. It returns the live X11 override-redirect
flag, `false` for managed or Wayland windows, and `nil` for an invalid or no
longer live address. Menus and tooltips with this flag own their placement and
should be excluded from policies intended for managed windows. The query is
read-only and does not depend on application names, window sizes or hints about
decorations.
- **For other Lua code:** `hl.plugin.xcsd.drag_active()` returns whether Hyprland's native drag is running.
- **Debug trace:** set `HYPR_XCSD_DEBUG=1` in Hyprland's environment before the plugin first loads in a session. The setting is read once per session: unloading and reloading may reuse the same resident code, which keeps the first value. Decisions are logged to `$XDG_RUNTIME_DIR/hypr-xcsd.log`.

## Develop

```sh
make         # builds hypr-xcsd.so against the Hyprland headers pkg-config finds
make test    # policy, maintenance and hook-symbol checks; no compositor needed
```

- **Omarchy's keep-below-bar module:** `make test KEEP_BELOW_BAR=~/.config/hypr/keep-below-bar.lua` also checks it.
- **Live X11 test:** `tests/x11-decoration.py` runs against a real Xwayland. It requires `XCSD_DISPOSABLE=1` and must only be pointed at a throwaway nested Hyprland, never your desktop session.
- **Live maximize test:** `tests/x11-maximize.py` has the same requirements, plus the window rules in its docstring and real pointer clicks in the nested compositor (for example from a virtual pointer bound to it). It writes each step that needs a click to `$XCSD_STATUS`.
- **Live minimize test:** `tests/x11-minimize.py` works the same way and watches Hyprland's event socket for the minimize request. With `XCSD_EXPECT_DOCK=1` it also checks that the config's `window.minimize` handler moved the window to `special:minimized`.
- **Live Wayland test:** `tests/wayland-csd.py` needs the same disposable nested compositor (`XCSD_DISPOSABLE=1`, never your desktop session), Omarchy's titlebar plugin (`hyprbars`), and real pointer clicks through a virtual pointer. It builds a test-only Wayland protocol logger with `cc` and loads it into the disposable compositor to check the actual configure states. It also uses `wayland-scanner` and `wayland-protocols` to build a client that waits to map until the plugin loads. It samples a test pattern with `grim` inside the nested compositor and checks overlapping windows, partial repaints and damage when a child surface moves or unmaps. The temporary hiding rule enables background rendering for the nested output so clients receive frame callbacks between clicks.
- **Testing local changes through hyprpm:** register your checkout with `hyprpm add "file://$PWD"`. hyprpm builds committed source only, so commit before running `hyprpm update`.
- **Contributor guardrails:** `AGENTS.md`.

## Remove

```sh
hyprpm disable hypr-xcsd
hyprpm remove hypr-xcsd
```

Then delete the `xcsd.lua` load block and file, the post-update hook if no other hyprpm plugin needs it, and reset `button-layout` with `gsettings set org.gnome.desktop.wm.preferences button-layout ':'` if you changed it.
