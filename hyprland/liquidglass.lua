-- Liquid Glass drawn by Hyprland (plugin ~/.local/src/hypr-liquidglass, built by ~/.config/hypr-macshell/build-plugins.sh).
-- MacShell reports its glass panes (CompositorGlass.qml / GlassReg.qml); the plugin draws them from the real frame, so the
-- glass is instant, always in step with what is behind it, and MacShell builds no backdrops of its own.
-- Without the plugin (not built yet, or it failed) MacShell keeps drawing its own glass: nothing to do here.
do
    local so = os.getenv("HOME") .. "/.local/lib/hyprland/hypr-liquidglass.so"
    local f = io.open(so, "r")
    if f then
        f:close()
        local ok = pcall(hl.plugin.load, so)
        if not ok then
            hl.exec_cmd("notify-send 'liquidglass' 'Could not load the Liquid Glass plugin (rebuild it: build-plugins.sh)'")
        end
    end
end

-- The plugin puts its glass where Hyprland would draw the blur behind these layers, and only where the layer has a pixel at
-- all (GlassReg draws a 1/255 mask), hence ignore_alpha = 0. Same rule names as in hyprland.lua: these replace those.
for _, ns in ipairs({ "macdock-left", "macwidgets", "macbar", "macspot", "macswitch", "macosd", "macwall", "macdesktop" }) do   -- more as their panes move to compositor glass
    hl.layer_rule({ name = ns, match = { namespace = ns }, blur = true, ignore_alpha = 0.0, no_anim = true })
end
