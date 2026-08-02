-- Validate native D3D12VA across in-process codec/resolution/format changes.

local opts = {count = 2}
require "mp.options".read_options(opts, "d3d12-playlist-transition")

local index = 0
local failed = false

local function fail(message)
    if failed then
        return
    end
    failed = true
    mp.msg.error("D3D12 transition: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function validate_frame(attempt)
    if failed then
        return
    end
    local hwdec = mp.get_property("hwdec-current")
    local pixel_format = mp.get_property("video-params/pixelformat")
    local hw_format = mp.get_property("video-params/hw-pixelformat")
    local width = mp.get_property_number("video-params/w", 0)
    local height = mp.get_property_number("video-params/h", 0)
    local codec = mp.get_property("video-format") or "unknown"
    local valid_hw_format = hw_format == "nv12" or hw_format == "p010" or
                            hw_format == "p012"
    if hwdec == "d3d12va" and pixel_format == "d3d12" and valid_hw_format and
       width > 0 and height > 0 then
        mp.msg.warn(string.format(
            "D3D12 transition: file %d/%d native %s %s %dx%d ok",
            index, opts.count, codec, hw_format, width, height))
        if index >= opts.count then
            mp.msg.warn("D3D12 transition: completed")
            mp.commandv("quit", "0")
        else
            mp.add_timeout(0.15, function()
                mp.commandv("playlist-next", "force")
            end)
        end
        return
    end
    if attempt >= 50 then
        fail(string.format(
            "file %d did not expose native d3d12va/d3d12/NV12-P012 frames " ..
            "(hwdec=%s, pixel=%s, hardware=%s, size=%dx%d)",
            index, tostring(hwdec), tostring(pixel_format), tostring(hw_format),
            width, height))
        return
    end
    mp.add_timeout(0.1, function()
        validate_frame(attempt + 1)
    end)
end

mp.register_event("file-loaded", function()
    index = index + 1
    mp.add_timeout(0.1, function()
        validate_frame(1)
    end)
end)
