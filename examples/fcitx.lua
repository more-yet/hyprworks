local hw = require("hyprworks")
local bus = assert(hw.dbus {bus = "session"})
local window, pending, config, owner
local uri = "fcitx://config/global"
local settings = {
    {key = "ActiveByDefault", label = "Activate input method by default", choices = {"False", "True"}},
    {key = "ShareInputState", label = "Share input state", choices = {"No", "Program", "All"}},
    {key = "PreeditEnabledByDefault", label = "Show preedit in applications", choices = {"False", "True"}},
    {key = "ShowInputMethodInformation", label = "Show input method information", choices = {"False", "True"}},
    {key = "DefaultPageSize", label = "Candidates per page", minimum = 1, maximum = 10},
}

local function message(text)
    assert(window:find("status"):set {text = text})
end

local function set_editable(enabled)
    for _, setting in ipairs(settings) do
        local control = window:find(setting.choices and "edit:" .. setting.key or setting.key)
        if control then assert(control:set {enabled = enabled}) end
    end
end

local function call(member, signature, arguments)
    if pending then return end
    local id, err = bus:call {
        destination = member == "GetConfig" and "org.fcitx.Fcitx5" or owner,
        path = "/controller", interface = "org.fcitx.Fcitx.Controller1",
        member = member, signature = signature, arguments = arguments, timeout = 10000,
    }
    if not id then message(err); return end
    pending = {id = id, member = member}
    set_editable(false)
    message(member == "GetConfig" and "Loading…" or "Saving…")
end

local function button(label, activate)
    return {kind = "button", width = 248, height = 40,
        background = "#303640", focus_color = "#80bfff", focus_width = 2,
        accessibility = {name = label}, on_activate = activate,
        children = {{kind = "text", text = label, font = "Sans 11", color = "#ffffff",
            width = 248, height = 40, align = "center", valign = "center"}}}
end

local function render()
    local rows = {}
    local behavior = config and config.value.Behavior.value
    for _, setting in ipairs(settings) do
        local value = behavior and behavior[setting.key]
        if value then
            assert(value.signature == "s", "unexpected Fcitx setting type")
            rows[#rows + 1] = {kind = "text", text = setting.label, font = "Sans 11", color = "#ffffff"}
            if setting.choices then
                local control = button(value.value, function()
                    if pending then return end
                    local index
                    for i, choice in ipairs(setting.choices) do
                        if choice == value.value then index = i; break end
                    end
                    value.value = setting.choices[index and index % #setting.choices + 1 or 1]
                    assert(window:find(setting.key):set {text = value.value})
                    message("Unsaved changes")
                end)
                control.id = "edit:" .. setting.key
                control.accessibility.name = setting.label
                control.children[1].id = setting.key
                rows[#rows + 1] = control
            else
                rows[#rows + 1] = {kind = "input", id = setting.key, text = value.value,
                    width = 248, height = 40, font = "Sans 11", color = "#ffffff", background = "#303640",
                    focus_color = "#80bfff", focus_width = 2, accessibility = {name = setting.label}}
            end
        end
    end
    rows[#rows + 1] = {kind = "text", id = "status", text = config and "Settings loaded" or "",
        font = "Sans 11", color = "#80bfff", width = 512, wrap = true}
    rows[#rows + 1] = {kind = "row", gap = 16, children = {
        button("Reload", function() call("GetConfig", "s", {uri}) end),
        button("Save", function()
            if pending or not config then return end
            for _, setting in ipairs(settings) do
                if not setting.choices and behavior[setting.key] then
                    local text = window:find(setting.key):state().text
                    local value = tonumber(text)
                    if not value or value % 1 ~= 0 or value < setting.minimum or value > setting.maximum then
                        message(setting.label .. ": enter an integer from " .. setting.minimum .. " to " .. setting.maximum)
                        return
                    end
                    behavior[setting.key].value = tostring(math.tointeger(value))
                end
            end
            call("SetConfig", "sv", {uri, config})
        end),
    }}
    assert(window:set_content {kind = "scroll", horizontal = false, background = "#20242c", padding = 24,
        children = {{kind = "column", width = 512, gap = 12, children = rows}}})
end

window = assert(hw.window {title = "Fcitx preferences", app_id = "hyprworks-fcitx", width = 560, height = 640,
    on_close = function() hw.quit(0) end,
    on_input = function(_, event)
        if event.kind == "key" and event.pressed and event.key == "Escape" then hw.quit(0); return true end
    end})
render()
bus:on_event(function(_, event)
    if event.kind ~= "reply" or not pending or event.id ~= pending.id then return end
    local member = pending.member
    pending = nil
    set_editable(true)
    if event.error then message(event.error); return end
    if member == "GetConfig" then
        config, owner = event.arguments[1], event.sender
        assert(config.signature == "a{sv}" and config.value.Behavior.signature == "a{sv}",
            "unexpected Fcitx global configuration")
        render()
    else
        call("GetConfig", "s", {uri})
    end
end)
bus:on_status(function()
    local status = bus:status()
    if status.phase == "failed" then pending = nil; set_editable(true); message(status.error) end
end)
call("GetConfig", "s", {uri})
