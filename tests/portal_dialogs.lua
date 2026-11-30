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
    assert(hw.load_image({data = '<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16"/>',
        max_width = 8, max_height = 8}, function(_, loaded) resume(loaded) end))
    local loaded = coroutine.yield()
    assert(loaded.success, loaded.error)
    assert(loaded.source:encode(function(operation, encoded) operation:close(); resume(encoded) end))
    local encoded = coroutine.yield()
    assert(encoded.success, encoded.error)
    send(frontend, "org.freedesktop.impl.portal.Screenshot", "Screenshot", "ossa{sv}",
        {request, "org.hyprworks.Test", "", {}}, function(event) result = success(event) end)
    barrier(frontend)
    local screenshot = assert(dialogs(ui)[1])
    local mutable = assert(hw.dbus_fd(0))
    assert(respond(ui, screenshot, {image = variant("h", mutable)}).error)
    mutable:close()
    success(respond(ui, screenshot, {image = variant("h", encoded.fd)}))
    encoded.fd:close()
    assert(ui:release_name("org.hyprworks.PortalUI"))
    ui:close()
    ui = connect("org.hyprworks.PortalUI")
    attach(ui)
    while not result do hw.timer(5, function() resume() end); coroutine.yield() end
    assert(result[1] == 0)
    local saved = result[2].uri.value:gsub("^file://", ""):gsub("%%(%x%x)", function(byte) return string.char(tonumber(byte, 16)) end)
    assert(assert(hw.read_file(saved, 65536)):sub(1, 8) == "\137PNG\r\n\26\n")
    assert(respond(ui, screenshot, {}, 1).error)
    result = nil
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

    local notifications = "org.freedesktop.impl.portal.Notification"
    local function notify(title)
        success(call(frontend, notifications, "AddNotification", "ssa{sv}", {"org.hyprworks.Test", "lifetime",
            {title = variant("s", title), ["default-action"] = variant("s", "inspect")}}))
        return assert(dialogs(ui)[1])
    end
    local previous = notify("Before")
    local replacement = notify("After")
    assert(previous.id.value ~= replacement.id.value)
    assert(call(ui, control, "NotificationAction", "tus", {previous.id.value, 0, ""}).error)
    success(call(ui, control, "Close", "t", {replacement.id.value}))
    assert(call(ui, control, "NotificationAction", "tus", {replacement.id.value, 0, ""}).error)
    assert(#dialogs(ui) == 0)

    -- Invalid file decisions preserve the pending transaction; cancellation retires it.
    local files = "org.freedesktop.impl.portal.FileChooser"
    local function open_files(member, options)
        result = nil
        send(frontend, files, member, "osssa{sv}", {request, "org.hyprworks.Test", "", "Files", options},
            function(event) result = success(event) end)
        barrier(frontend)
        return assert(dialogs(ui)[1])
    end
    local selection = open_files("OpenFile", {multiple = variant("b", true),
        current_folder = variant("ay", "/tmp/opencode\0"), ignored = variant("u", 7)})
    assert(respond(ui, selection, {uris = variant("as", {"file:///tmp/a", "file://localhost/tmp/a"})}).error)
    assert(not result and #dialogs(ui) == 1)
    success(respond(ui, selection, {uris = variant("as", {"file://localhost/tmp/a%20b"})}))
    barrier(frontend)
    assert(result[1] == 0)
    local saving = open_files("SaveFiles", {files = variant("aay", {"one\0", "two\0"})})
    assert(respond(ui, saving, {uris = variant("as", {"file:///tmp/one"})}).error)
    success(call(frontend, "org.freedesktop.impl.portal.Request", "Close", "", {}, request))
    barrier(frontend)
    assert(result[1] == 1 and respond(ui, saving, {}, 1).error)

    local printing = "org.freedesktop.impl.portal.Print"
    local directory = assert(hw.temp_dir(os.getenv("TMPDIR") or "/tmp"))
    local printed = directory .. "/printed.pdf"
    result = nil
    send(frontend, printing, "PreparePrint", "osssa{sv}a{sv}a{sv}",
        {request, "org.hyprworks.Test", "", "Descriptor lifetime", {}, {}, {}},
        function(event) result = success(event) end)
    local preparation
    repeat
        hw.timer(20, function() resume() end); coroutine.yield()
        preparation = dialogs(ui)[1]
    until preparation and preparation.options.value.phase.value == "choosing"
    local print_settings = {["output-uri"] = variant("s", "file://" .. printed)}
    success(respond(ui, preparation, {settings = variant("a{sv}", print_settings), ["page-setup"] = variant("a{sv}", {})}))
    barrier(frontend)
    local token = assert(result[2].token)
    local document = assert(hw.dbus_fd(0))
    result = nil
    send(frontend, printing, "Print", "osssha{sv}",
        {request, "org.hyprworks.Test", "", "Descriptor lifetime", document, {token = token}},
        function(event) result = success(event) end)
    document:close()
    repeat hw.timer(20, function() resume() end); coroutine.yield() until result
    assert(result[1] == 0 and assert(hw.read_file(printed, 1024)):find("portal descriptor fixture", 1, true))
    -- The prepared authorization is consumed, even when a caller repeats its token.
    document = assert(hw.dbus_fd(0))
    result = nil
    send(frontend, printing, "Print", "osssha{sv}",
        {request, "org.hyprworks.Test", "", "Consumed token", document, {token = token}},
        function(event) result = success(event) end)
    document:close()
    barrier(frontend)
    local repeated = assert(dialogs(ui)[1])
    success(call(frontend, "org.freedesktop.impl.portal.Request", "Close", "", {}, request))
    barrier(frontend)
    assert(result[1] == 1 and respond(ui, repeated, {}, 1).error)
    assert(os.remove(printed)); assert(os.remove(directory))

    local email = "org.freedesktop.impl.portal.Email"
    for attempt = 1, 2 do
        result = nil
        send(frontend, email, "ComposeEmail", "ossa{sv}", {request, "org.hyprworks.Test", "",
            {addresses = variant("as", {"fixture@example.invalid"}), subject = variant("s", "Lifetime & cancellation")}},
            function(event) result = success(event) end)
        if attempt ~= 1 then call(frontend, "org.freedesktop.impl.portal.Request", "Close", "", {}, request) end
        while not result do hw.timer(10, function() resume() end); coroutine.yield() end
        assert(result[1] == 0 or (attempt ~= 1 and result[1] == 1))
    end

    -- Session and request closure release shortcut proxies and consent state.
    local shortcuts = "org.freedesktop.impl.portal.GlobalShortcuts"
    local session_path = path .. "/session/dialogs/test"
    success(call(frontend, shortcuts, "CreateSession", "oosa{sv}", {request, session_path, "org.hyprworks.Test", {}}))
    local bound = success(call(frontend, shortcuts, "BindShortcuts", "ooa(sa{sv})sa{sv}",
        {request, session_path, {{"lifetime", {description = variant("s", "Lifetime fixture")}}}, "", {}}))
    assert(bound[1] == 0)
    success(call(frontend, "org.freedesktop.impl.portal.Session", "Close", "", {}, session_path))
    assert(call(frontend, shortcuts, "ListShortcuts", "oo", {request, session_path}).error)

    local capture = "org.freedesktop.impl.portal.InputCapture"
    local capabilities = success(call(frontend, "org.freedesktop.DBus.Properties", "Get", "ss",
        {capture, "SupportedCapabilities"}))[1].value
    if capabilities > 0 then
        success(call(frontend, capture, "CreateSession2", "osa{sv}", {session_path, "org.hyprworks.Test", {}}))
        result = nil
        send(frontend, capture, "Start", "oossa{sv}", {request, session_path, "org.hyprworks.Test", "",
            {capabilities = variant("u", 3)}}, function(event) result = success(event) end)
        barrier(frontend)
        local session = success(call(ui, control, "Snapshot", "", {}))[2][1]
        assert(session.kind.value == "input")
        success(respond(ui, session, {}))
        barrier(frontend)
        assert(result[1] == 0)
        local fd = success(call(frontend, capture, "ConnectToEIS", "osa{sv}", {session_path, "org.hyprworks.Test", {}}))[1]
        assert(fd:fileno() >= 0)
        assert(call(frontend, capture, "ConnectToEIS", "osa{sv}", {session_path, "org.hyprworks.Test", {}}).error)
        local zones = success(call(frontend, capture, "GetZones", "oosa{sv}", {request, session_path, "org.hyprworks.Test", {}}))
        local barriers = success(call(frontend, capture, "SetPointerBarriers", "oosa{sv}aa{sv}u",
            {request, session_path, "org.hyprworks.Test", {},
                {{barrier_id = variant("u", 1), position = variant("(iiii)", {0, 0, 20, 20})}}, zones[2].zone_set.value}))
        assert(#barriers[2].failed_barriers.value == 1)
        success(call(frontend, "org.freedesktop.impl.portal.Session", "Close", "", {}, session_path))
        fd:close()
        assert(respond(ui, session, {}).error)
        print("Input capture: native session destruction, single-use EIS handoff, invalid barrier rejection passed")
    else
        print("Input capture: compositor protocol v2 unavailable; live EIS check skipped")
    end

    local options, choices = {}, {}
    for i = 1, 32 do options[i] = {tostring(i), "Option"} end
    for i = 1, 16 do choices[i] = {tostring(i), "Choice", options, "1"} end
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
    print("Portal dialogs: owner generations, atomic decisions, cancellation, shortcut lifetime and bounded capacity passed")
    hw.quit(0)
end)
hw.timer(20000, function() error("portal dialog lifetime check timed out") end)
resume()
