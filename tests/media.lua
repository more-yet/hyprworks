local hw = require("hyprworks")
local directory = assert(hw.temp_dir(os.getenv("TMPDIR") or "/tmp"))
local output = assert(hw.outputs()[1]).name
local png, crop, video = directory .. "/capture.png", directory .. "/crop.png", directory .. "/recording.mkv"
local saved, loaded, recorded, frames = 0, 0, false, 0
local preview = assert(hw.window {width = 64, height = 64, title = "Hyprworks preview ownership check"})
local capture = assert(hw.hyprland.capture_output({output = output, max_width = 128, max_height = 128, once = true},
    function(_, event)
        assert(event.kind == "frame", event.error)
        frames = frames + 1
        local source = event.source:crop(0, 0, 16, 16)
        local composed = hw.compose_images{width = 32, height = 32, layers = {{source = source, width = 32, height = 32}}}
        local function loaded_preview(_, event)
            assert(not event.error, event.error)
            loaded = loaded + 1
            if loaded ~= 2 then return end
            hw.timer(100, function()
                local function copied(operation, result)
                    assert(result.success, result.error)
                    operation:close()
                    saved = saved + 1
                end
                composed:save(png, copied)
                source:save(crop, copied)
                preview:close()
                source, composed = nil, nil
                collectgarbage("collect")
            end)
        end
        assert(preview:set_content {kind = "row", children = {
            {kind = "image", source = source, on_loaded = loaded_preview},
            {kind = "image", source = composed, on_loaded = loaded_preview},
        }})
    end))
local recording = hw.record({output = output, path = video, max_fps = 10}, function(operation, result)
    assert(result.success, result.error)
    operation:close()
    recorded = true
end)
hw.timer(1500, function() recording:stop() end)
hw.timer(20, function(timer)
    if saved ~= 2 or not recorded then timer:start(20); return end
    assert(frames == 1 and loaded == 2)
    for path, size in pairs {[png] = 32, [crop] = 16} do
        local data = assert(hw.read_file(path, 65536))
        assert(data:sub(1, 8) == "\137PNG\r\n\26\n")
        local width, height = string.unpack(">I4I4", data, 17)
        assert(width == size and height == size)
    end
    capture:close()
    assert(os.remove(png)); assert(os.remove(crop)); assert(os.remove(video)); assert(os.remove(directory))
    print("Media: cropped/composed preview load, delayed PNG copy, image ownership and recording finalization passed")
    hw.quit(0)
end)
hw.timer(15000, function() error("media lifetime check timed out") end)
