-- Install this config fragment in ~/.config/hypr/xcsd.lua.
-- hyprpm owns builds, enabled state, and plugin loading; this only configures it.
hl.permission({ binary = "/usr/bin/hyprpm", type = "plugin", mode = "allow" })
hl.on("hyprland.start", function()
  hl.exec_cmd('hyprpm reload; "$HOME/.local/bin/hypr-xcsd-check" --notify')
  -- Windows that draw their own frame lose Omarchy's bar (below), so they need
  -- their own buttons. Omarchy sets GTK's layout to ":" (none) at first run
  -- because its bar sits over GTK header bars; set it here, at every login, so
  -- this file alone carries the whole customization across updates and
  -- reinstalls. Removing this file: run the same command with ':'.
  hl.exec_cmd("gsettings set org.gnome.desktop.wm.preferences button-layout ':minimize,maximize,close'")
end)

-- Hide Omarchy's duplicate titlebar for windows detected by hypr-xcsd. Without
-- hyprbars there is no titlebar, and the rule's field would be an error that
-- skips the rest of this file.
if hl.plugin and hl.plugin.hyprbars then
  hl.window_rule({ name = "hypr-xcsd-no-titlebar", match = { tag = "x11-csd" }, ["hyprbars:no_bar"] = true })
  -- Native Wayland windows that draw their own frame get no bar either; windows
  -- that request server-side decorations keep Omarchy's bar.
  hl.window_rule({ name = "hypr-xcsd-wayland-no-titlebar", match = { tag = "wayland-csd" }, ["hyprbars:no_bar"] = true })
end

-- hypr-xcsd announces a clicked minimize button (x11-csd or native Wayland)
-- as Hyprland's window.minimize request; route every mapped window's minimize
-- request (X11 and Wayland, any tag, including taskbar foreign-toplevel
-- requests) to the dock as Super + M does.
local ok, err = pcall(hl.on, "window.minimize", function(window, minimized)
  if minimized and window and window.mapped then
    -- If an Omarchy update drops the script, say so instead of doing nothing.
    hl.exec_cmd("if command -v omarchy-hyprland-window-minimize >/dev/null; then omarchy-hyprland-window-minimize " ..
      window.address .. "; else notify-send -u critical hypr-xcsd 'omarchy-hyprland-window-minimize is missing: see window.minimize in xcsd.lua'; fi")
  end
end)
if not ok then print("xcsd: no window.minimize event (Hyprland < 0.57): " .. tostring(err)) end
