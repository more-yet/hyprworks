local hw = require("hyprworks")
local kind, title, message = arg[1], arg[2], arg[3]
if (kind ~= "message" and kind ~= "confirm" and kind ~= "input") or not title or not message then
    io.stderr:write("usage: dialog.lua message|confirm|input TITLE MESSAGE [INITIAL]\n")
    hw.quit(2)
    return
end

local window
local function finish(accepted)
    if accepted and kind == "input" then
        local ok, err = io.stdout:write(window:find("value"):state().text, "\n")
        if not ok then io.stderr:write(err, "\n"); hw.quit(2); return end
        ok, err = io.stdout:flush()
        if not ok then io.stderr:write(err, "\n"); hw.quit(2); return end
    end
    hw.quit(accepted and 0 or 1)
end

local function button(id, label, accepted)
    return {kind = "button", id = id, width = 216, height = 40,
        background = "#303640", focus_color = "#80bfff", focus_width = 2,
        accessibility = {name = label}, on_activate = function() finish(accepted) end,
        children = {{kind = "text", text = label, font = "Sans 11", color = "#ffffff",
            width = 216, height = 40, align = "center", valign = "center"}}}
end

window = assert(hw.window {title = title, app_id = "hyprworks-dialog", width = 512, height = 280,
    on_close = function() finish(false) end,
    on_input = function(_, event)
        if event.kind ~= "key" or not event.pressed then return end
        if event.key == "Escape" then finish(false); return true end
        if event.key == "Return" and kind == "input" then finish(true); return true end
    end})
local rows = {{kind = "text", text = message, font = "Sans 11", color = "#ffffff",
    width = 464, wrap = true}}
if kind == "input" then
    rows[#rows + 1] = {kind = "input", id = "value", text = arg[4] or "", font = "Sans 11",
        color = "#ffffff", background = "#303640", width = 464, height = 40,
        focus_color = "#80bfff", focus_width = 2, accessibility = {name = message}}
end
local buttons = {}
if kind ~= "message" then buttons[#buttons + 1] = button("cancel", "Cancel", false) end
buttons[#buttons + 1] = button("accept", "OK", true)
rows[#rows + 1] = {kind = "row", gap = 16, width = 464, children = buttons}
assert(window:set_content {kind = "scroll", horizontal = false, background = "#20242c", padding = 24,
    children = {{kind = "column", width = 464, gap = 16, children = rows}}})
assert(window:find(kind == "input" and "value" or kind == "confirm" and "cancel" or "accept"):focus())
