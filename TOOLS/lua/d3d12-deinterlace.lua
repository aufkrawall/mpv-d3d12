-- User-run acceptance: GPU format, field-rate cadence, progressive output,
-- and seek/flush. Pixel quality is covered by offscreen readback + manual clips.
local opts = {automatic = true, progressive = false, fps = 25}
require("mp.options").read_options(opts, "d3d12-deinterlace")

local ready = false
local confirmations = 0
local phase = 0
local last_time

mp.register_event("playback-restart", function()
    ready = true
    confirmations = 0
    last_time = nil
end)

mp.observe_property("time-pos", "number", function(_, value)
    if not ready or not value or value == last_time then return end
    last_time = value
    local expected = opts.fps * (opts.progressive and 1 or 2)
    local fps = mp.get_property_number("estimated-vf-fps", 0)
    local active = mp.get_property_native("deinterlace-active")
    local interlaced = mp.get_property_native("video-frame-info/interlaced")
    local format = mp.get_property("video-out-params/pixelformat")
    local hwdec = mp.get_property("hwdec-current")
    local should_be_active = opts.automatic and not opts.progressive
    if math.abs(fps - expected) > 0.1 or active ~= should_be_active or
       interlaced ~= false or format ~= "d3d12" or hwdec ~= "d3d12va" then
        confirmations = 0
        return
    end
    confirmations = confirmations + 1
    if confirmations < 12 then return end
    if phase == 0 then
        mp.msg.warn("D3D12 deinterlace acceptance: field cadence and GPU output ok")
        phase = 1
        ready = false
        mp.commandv("seek", "0", "absolute+exact")
    else
        mp.msg.warn(string.format("D3D12 deinterlace acceptance: %.3f fps progressive, seek/flush ok", fps))
        mp.commandv("quit", "0")
    end
end)
