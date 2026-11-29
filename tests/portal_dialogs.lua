local hw = require("hyprworks")
local backend, path = "org.freedesktop.impl.portal.desktop.hyprworks", "/org/freedesktop/portal/desktop"
local control = "org.hyprworks.Portal"
local chooser, access = "org.freedesktop.impl.portal.AppChooser", "org.freedesktop.impl.portal.Access"
local request = path .. "/request/dialogs/test"
local pending, task = {}, nil
local function resume(value)
    local ok, err = coroutine.resume(task, value)
    assert(ok, err)
end
local function connect(name)
    local bus = assert(hw.dbus {bus = "session"})
    pending[bus] = {}
    bus:on_event(function(_, event)
        if event.kind == "name_acquired" then resume()
        elseif event.kind == "name_failed" then error(event.error)
        elseif event.kind == "reply" then
            local done = assert(pending[bus][event.id])
            pending[bus][event.id] = nil
            done(event)
        end
    end)
    assert(bus:request_name(name))
    coroutine.yield()
    return bus
end
local function send(bus, interface, member, signature, arguments, done, target)
    local id = assert(bus:call {destination = backend, path = target or path, interface = interface,
        member = member, signature = signature, arguments = arguments, timeout = 15000})
    pending[bus][id] = done
end
local function call(bus, interface, member, signature, arguments, target)
    send(bus, interface, member, signature, arguments, resume, target)
    return coroutine.yield()
end
local function success(event)
    assert(not event.error, event.error)
    return event.arguments
end
local function variant(signature, value) return {signature = signature, value = value} end
local function attach(ui)
    success(call(ui, control, "Attach", "u(ddd)uu", {0, {-1, -1, -1}, 0, 0}))
end
local function dialogs(ui) return success(call(ui, control, "Snapshot", "", {}))[4] end
local function barrier(frontend)
    success(call(frontend, "org.freedesktop.impl.portal.Settings", "Read", "ss",
        {"org.freedesktop.appearance", "color-scheme"}))
end
local function respond(ui, dialog, results, code)
    return call(ui, control, "Respond", "ttua{sv}",
        {dialog.id.value, dialog.revision.value, code or 0, results})
end
local function application(frontend, target, done)
    send(frontend, chooser, "ChooseApplication", "ossasa{sv}",
        {target, "org.hyprworks.Test", "", {"org.test.First"}, {}}, done)
end
task = coroutine.create(function()
    local frontend = connect("org.freedesktop.portal.Desktop")
    local ui = connect("org.hyprworks.PortalUI")
    attach(ui)
    local result
    application(frontend, request, function(event) result = success(event) end)
    barrier(frontend)
    local original = assert(dialogs(ui)[1])
    -- A replacement UI recovers the same request; the old connection loses authority.
    local old_ui = ui
    assert(old_ui:release_name("org.hyprworks.PortalUI"))
    ui = connect("org.hyprworks.PortalUI")
    attach(ui)
    local recovered = assert(dialogs(ui)[1])
    assert(recovered.id.value == original.id.value)
    assert(respond(old_ui, original, {}, 1).error)
    success(call(frontend, chooser, "UpdateChoices", "oas", {request, {"org.test.Second"}}))
    local updated = assert(dialogs(ui)[1])
    assert(respond(ui, original, {choice = variant("s", "org.test.First")}).error)
    assert(respond(ui, updated, {choice = variant("s", "org.test.First")}).error)
    assert(not result)
    success(respond(ui, updated, {choice = variant("s", "org.test.Second")}))
    barrier(frontend)
    assert(result[1] == 0 and result[2].choice.value == "org.test.Second")
    assert(respond(ui, updated, {}, 1).error and #dialogs(ui) == 0)

    local choices = {
        {"remember", "Remember", {}, "false"},
        {"mode", "Mode", {{"once", "Once"}, {"always", "Always"}}, "once"},
    }
    local function open_access(options)
        result = nil
        send(frontend, access, "AccessDialog", "osssssa{sv}",
            {request, "org.hyprworks.Test", "", "Permission", "Question", "Details", options},
            function(event) result = success(event) end)
        barrier(frontend)
        return assert(dialogs(ui)[1])
    end
    local permission = open_access({choices = variant("a(ssa(ss)s)", choices)})
    assert(respond(ui, permission, {choices = variant("a(ss)", {{"remember", "true"}, {"mode", "missing"}})}).error)
    assert(not result)
    success(call(frontend, "org.freedesktop.impl.portal.Request", "Close", "", {}, request))
    barrier(frontend)
    assert(result[1] == 1)
    local replacement = open_access({choices = variant("a(ssa(ss)s)", choices)})
    assert(respond(ui, permission, {}, 1).error)
    success(respond(ui, replacement, {choices = variant("a(ss)", {{"mode", "always"}, {"remember", "true"}})}))
    barrier(frontend)
    assert(result[1] == 0)
    assert(#dialogs(ui) == 0)

    -- Caller disappearance retires its request exports as well as retained data.
    application(frontend, request, function() error("departed caller received a reply") end)
    barrier(frontend)
    local abandoned = assert(dialogs(ui)[1])
    assert(frontend:release_name("org.freedesktop.portal.Desktop"))
    frontend:close()
    frontend = connect("org.freedesktop.portal.Desktop")
    barrier(frontend)
    assert(#dialogs(ui) == 0 and respond(ui, abandoned, {}, 1).error)

    local options, choices = {}, {}
    for i = 1, 32 do options[i] = {tostring(i), "Option"} end
    for i = 1, 32 do choices[i] = {tostring(i), "Choice", options, "1"} end
    local cancelled = 0
    for i = 1, 16 do
        send(frontend, access, "AccessDialog", "osssssa{sv}",
            {request .. i, "", "", "", "", "", {choices = variant("a(ssa(ss)s)", choices)}},
            function(event)
                assert(success(event)[1] == 1)
                cancelled = cancelled + 1
            end)
    end
    barrier(frontend)
    assert(call(frontend, chooser, "ChooseApplication", "ossasa{sv}",
        {request, "", "", {}, {}}).error)
    local full = dialogs(ui)
    assert(#full == 16)
    for _, dialog in ipairs(full) do success(call(ui, control, "Close", "t", {dialog.id.value})) end
    barrier(frontend)
    assert(cancelled == 16 and #dialogs(ui) == 0)
    print("Portal dialogs: UI ownership/reconnect, stale revisions, atomic decisions, cancellation, caller departure and capacity recovery passed")
    hw.quit(0)
end)
hw.timer(20000, function() error("portal dialog lifetime check timed out") end)
resume()
