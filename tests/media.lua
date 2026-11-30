local hw = require("hyprworks")
local directory = assert(hw.temp_dir(os.getenv("TMPDIR") or "/tmp"))
local output = assert(hw.outputs()[1]).name
local png, video = directory .. "/capture.png", directory .. "/recording.mkv"
local saved, recorded, frames = false, false, 0
local capture = assert(hw.hyprland.capture_output({output = output, max_width = 128, max_height = 128, once = true},
    function(_, event)
        assert(event.kind == "frame", event.error)
        frames = frames + 1
        local source = event.source:crop(0, 0, 16, 16)
        local composed = hw.compose_images{width = 32, height = 32, layers = {{source = source, width = 32, height = 32}}}
        composed:save(png, function(operation, result)
            assert(result.success, result.error)
            operation:close()
            saved = true
        end)
        source, composed = nil, nil
        collectgarbage("collect")
    end))
local recording = hw.record({output = output, path = video, max_fps = 10}, function(operation, result)
    assert(result.success, result.error)
    operation:close()
    recorded = true
end)
hw.timer(1500, function() recording:stop() end)
hw.timer(20, function(timer)
    if not saved or not recorded then timer:start(20); return end
    assert(frames == 1)
    capture:close()
    assert(os.remove(png)); assert(os.remove(video)); assert(os.remove(directory))
    print("Media: one-shot capture, image ownership, PNG delivery and recording finalization passed")
    hw.quit(0)
end)
hw.timer(15000, function() error("media lifetime check timed out") end)
