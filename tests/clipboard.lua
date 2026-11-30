local hw = require("hyprworks")
local source = os.getenv("HYPRWORKS_CLIPBOARD_SOURCE") == "1"
local published, reading = false, false
hw.on_clipboard(function(snapshot)
    local seat = snapshot.seats[1]
    if not seat or not seat.background or not seat.primary_available then return end
    if source then
        if published then return end
        published = true
        assert(hw.clipboard_write(seat.id, {{mime = "text/plain", data = "retained clipboard"}}))
        assert(hw.clipboard_write(seat.id, {{mime = "text/plain", data = "retained primary"}}, true))
        hw.timer(300, function() hw.quit(0) end)
    elseif #snapshot.history >= 2 and not reading then
        reading = true
        hw.timer(1000, function()
            local count = 0
            for _, primary in ipairs{false, true} do
                assert(hw.clipboard_read(seat.id, "text/plain", {primary = primary, limit = 1024}, function(data, err)
                    assert(data == (primary and "retained primary" or "retained clipboard"), err)
                    count = count + 1
                    if count == 2 then
                        hw.clipboard_forget()
                        hw.on_clipboard(nil)
                        print("Clipboard: background ownership, history, primary selection and departed source passed")
                        hw.quit(0)
                    end
                end))
            end
        end)
    end
end, {history = not source, persist = not source})
hw.timer(15000, function() error("clipboard lifetime check timed out") end)
