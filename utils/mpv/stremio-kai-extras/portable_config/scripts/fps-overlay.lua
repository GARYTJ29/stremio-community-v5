--[[
  @name FPS Overlay
  @description Small top-right readout of the frame rate actually leaving the
               filter chain, so frame generation can be checked at a glance.
               Toggled with Ctrl+O (webmods/UI/fg-toggle.js sends
               "toggle-fps-overlay"), or bind script-binding fps_overlay/toggle.
  @author stremio-community-v5

  Shows:
    output   fps after the filter chain (estimated-vf-fps): with FG 2x on 24 fps
             content this reads ~48
    source   the file's own frame rate (container-fps)
    display  refresh rate of the display mpv is on (display-fps), so it follows
             the window across monitors without any setup
    dropped  frames mpv dropped since the overlay was opened (decoder + output);
             a count that keeps climbing means the output rate is more than this
             display or GPU keeps up with
--]]

local mp = require "mp"

local overlay = mp.create_osd_overlay("ass-events")
local timer = nil
local base_drops = 0

local function drops()
    return (mp.get_property_number("frame-drop-count", 0) or 0) +
           (mp.get_property_number("decoder-frame-drop-count", 0) or 0)
end

local function fmt(v, unit)
    if not v or v <= 0 then return "--" end
    return string.format("%.2f %s", v, unit)
end

local function render()
    local fg = mp.get_property_native("user-data/kai/fg")
    local fg_text = (fg == "2" or fg == "3") and (fg .. "x") or (fg == "1" and "off" or "n/a")
    local lines = {
        "output   " .. fmt(mp.get_property_number("estimated-vf-fps"), "fps"),
        "source   " .. fmt(mp.get_property_number("container-fps"), "fps"),
        "display  " .. fmt(mp.get_property_number("display-fps"), "Hz"),
        "dropped  " .. tostring(drops() - base_drops),
        "FG       " .. fg_text,
    }
    -- \an9 = top right; small monospace-ish text with an outline so it reads
    -- on any picture. ASS needs \N for line breaks.
    overlay.data = "{\\an9\\fs22\\bord2\\shad0\\fnConsolas\\1c&HFFFFFF&\\3c&H000000&}" ..
                   table.concat(lines, "\\N")
    overlay:update()
end

local function toggle()
    if timer then
        timer:kill()
        timer = nil
        overlay:remove()
        return
    end
    base_drops = drops()
    render()
    timer = mp.add_periodic_timer(0.5, render)
end

mp.register_script_message("toggle-fps-overlay", toggle)
mp.add_key_binding(nil, "toggle", toggle)

-- A new file starts a new count.
mp.register_event("file-loaded", function()
    if timer then base_drops = drops() end
end)
