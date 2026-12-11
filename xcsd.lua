-- Install this config fragment in ~/.config/hypr/xcsd.lua.
-- hyprpm owns builds, enabled state, and plugin loading; this only configures it.
hl.permission({ binary = "/usr/bin/hyprpm", type = "plugin", mode = "allow" })
hl.on("hyprland.start", function()
  hl.exec_cmd('hyprpm reload; "$HOME/.local/bin/hypr-xcsd-check" --notify')
end)

-- Hide Omarchy's duplicate titlebar for windows detected by hypr-xcsd. Without
-- hyprbars there is no titlebar, and the rule's field would be an error that
-- skips the rest of this file.
if hl.plugin and hl.plugin.hyprbars then
  hl.window_rule({ name = "hypr-xcsd-no-titlebar", match = { tag = "x11-csd" }, ["hyprbars:no_bar"] = true })
end

-- hypr-xcsd announces an x11-csd window's own minimize button as Hyprland's
-- window.minimize request; minimize it to the dock as Super + M does.
-- Hyprland's other minimize requests (a taskbar's, through foreign-toplevel)
-- for these windows go to the dock too; other windows are left alone.
local function xcsd_tagged(window)
  for _, t in ipairs(window.tags or {}) do
    if t == "x11-csd" or t == "x11-csd*" then return true end
  end
  return false
end
local ok, err = pcall(hl.on, "window.minimize", function(window, minimized)
  if minimized and window and window.xwayland and window.mapped and xcsd_tagged(window) then
    -- If an Omarchy update drops the script, say so instead of doing nothing.
    hl.exec_cmd("if command -v omarchy-hyprland-window-minimize >/dev/null; then omarchy-hyprland-window-minimize " ..
      window.address .. "; else notify-send -u critical hypr-xcsd 'omarchy-hyprland-window-minimize is missing: see window.minimize in xcsd.lua'; fi")
  end
end)
if not ok then print("xcsd: no window.minimize event (Hyprland < 0.57): " .. tostring(err)) end
