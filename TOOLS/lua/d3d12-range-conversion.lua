-- Exercise the real Shift+L binding after rendered playback has started.
-- Progress follows time-pos notifications, with no timed keypress delays.
local options = {custom = false}
require("mp.options").read_options(options, "d3d12-range-conversion")

local modes = {"full-to-limited", "limited-to-full", "limited-to-full-2x", "no"}
local counts = {1, 1, 2, 0}
local started = false
local step = 0
local observed = 0
local last_time

local function fail(message)
    mp.msg.error("D3D12 range conversion: FAIL " .. message)
    mp.commandv("quit", "1")
end

local function advance()
    step = step + 1
    observed = 0
    if step > 8 then
        mp.msg.warn("D3D12 range conversion: done (" ..
                    (options.custom and "custom" or "native") .. ")")
        mp.commandv("quit", "0")
        return
    end
    mp.commandv("keypress", "L")
end

mp.register_event("playback-restart", function()
    if started then return end
    started = true
    advance()
end)

mp.observe_property("time-pos", "number", function(_, value)
    if not started or not value or value == last_time or step > 8 then return end
    last_time = value
    -- Allow the input command to run; then keep each mode for multiple
    -- playback notifications so real PRE/POST work can happen between keys.
    observed = observed + 1
    if observed < 4 then return end
    local index = (step - 1) % 4 + 1
    local actual = mp.get_property("video-range-conversion")
    local shaders = mp.get_property_native("glsl-shaders") or {}
    if options.custom then
        if actual ~= "no" or #shaders ~= counts[index] then
            return fail("custom binding was not used at step " .. step)
        end
    elseif actual ~= modes[index] or #shaders ~= 0 then
        return fail("native binding mismatch at step " .. step .. ": " .. tostring(actual))
    end
    mp.msg.warn("D3D12 range conversion: step " .. step ..
                ", native=" .. actual .. ", user hooks=" .. #shaders)
    advance()
end)
