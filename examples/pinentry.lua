local hw = require("hyprworks")
local pinentry = assert(hw.pinentry())
local window, current

local function dismiss()
    if window then
        for _, id in ipairs({"secret", "repeated"}) do
            local field = window:find(id)
            if field then field:set {text = ""} end
        end
        window:close()
        window = nil
    end
    current = nil
end

local function respond(decision)
    if not current or not window then return end
    local secret = decision == "accept" and window:find("secret")
    local repeated = decision == "accept" and window:find("repeated")
    local ok, err = pinentry:respond(current.id, decision,
        secret and secret:state().text or nil, repeated and repeated:state().text or nil)
    if ok then dismiss()
    else window:find("error"):set {text = err} end
end

local function button(label, decision, x)
    return {kind = "button", id = decision, x = x, width = 144, height = 40,
        background = "#303640", focus_color = "#80bfff", focus_width = 2,
        accessibility = {name = label}, on_activate = function() respond(decision) end,
        children = {{kind = "text", text = label, font = "Sans 11", color = "#ffffff",
            width = 144, height = 40, align = "center", valign = "center"}}}
end

pinentry:on_change(function()
    dismiss()
    current = pinentry:request()
    if not current then return end
    local fields, options = current.fields, current.options
    local rows = {
        {kind = "text", text = fields.description or "", font = "Sans 11", color = "#ffffff",
            width = 464, wrap = true},
    }
    if current.kind == "secret" then
        rows[#rows + 1] = {kind = "text", text = fields.prompt or options["default-prompt"] or "Passphrase",
            font = "Sans 11", color = "#ffffff"}
        rows[#rows + 1] = {kind = "input", id = "secret", width = 464, height = 40,
            font = "Sans 11", color = "#ffffff", background = "#303640", password = true, mask = "•",
            focus_color = "#80bfff", focus_width = 2, accessibility = {name = fields.prompt or "Passphrase"}}
        if fields["repeat"] then
            local label = fields["repeat"] ~= "" and fields["repeat"] or "Repeat passphrase"
            rows[#rows + 1] = {kind = "text", text = label, font = "Sans 11", color = "#ffffff"}
            rows[#rows + 1] = {kind = "input", id = "repeated", width = 464, height = 40,
                font = "Sans 11", color = "#ffffff", background = "#303640", password = true, mask = "•",
                focus_color = "#80bfff", focus_width = 2, accessibility = {name = label}}
        end
    end
    rows[#rows + 1] = {kind = "text", id = "error", text = fields.error or "",
        font = "Sans 11", color = "#ff9090", width = 464, wrap = true}
    local buttons = {}
    if current.kind ~= "message" then
        buttons[#buttons + 1] = button(fields.cancel or options["default-cancel"] or "Cancel", "cancel", 0)
    end
    if current.kind == "confirm" and fields.not_ok then
        buttons[#buttons + 1] = button(fields.not_ok, "reject", 160)
    end
    buttons[#buttons + 1] = button(fields.ok or options["default-ok"] or "OK", "accept", 320)
    rows[#rows + 1] = {kind = "box", width = 464, height = 40, children = buttons}
    window = assert(hw.window {title = fields.title or "Passphrase", app_id = "hyprworks-pinentry",
        width = 512, height = current.kind == "secret" and 420 or 260,
        on_close = function()
            if current then pinentry:respond(current.id, "cancel") end
            dismiss()
        end,
        on_input = function(_, event)
            if event.kind ~= "key" or not event.pressed then return end
            if event.key == "Escape" then respond("cancel"); return true end
            if event.key == "Return" and current and current.kind == "secret" then respond("accept"); return true end
        end})
    assert(window:set_content {kind = "scroll", horizontal = false, background = "#20242c", padding = 24,
        children = {{kind = "column", width = 464, gap = 12, children = rows}}})
    local focus = current.kind == "secret" and "secret" or
        current.kind == "confirm" and fields.focus ~= "ok" and "cancel" or "accept"
    assert(window:find(focus):focus())
end)

pinentry:on_status(function()
    local status = pinentry:status()
    if status.phase == "finished" or status.phase == "failed" then
        dismiss()
        if status.error then io.stderr:write(status.error, "\n") end
        hw.quit(status.phase == "finished" and 0 or 1)
    end
end)
