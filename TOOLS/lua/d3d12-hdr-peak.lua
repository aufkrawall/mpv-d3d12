-- Drive HDR peak detection through repeated resets and sample the peak the
-- tone mapper actually uses (video-out-params/avg-pq-y, max-pq-y, which mpv
-- fills from pl_renderer_get_hdr_metadata).
--
-- Two properties are under test. Every seek discards the detected peak, so each
-- one must be followed by a fresh "Peak detection primed" line: the tone map
-- has the new scene's peak on the first frame it displays, instead of showing
-- frames mapped from static metadata and then jumping. And between resets the
-- sampled peak may only ever move at the configured rate limit, which is what
-- keeps brightness changes in the source from pulsating the image.
--
-- Driven by TOOLS/d3d12-acceptance.py; this script exits mpv itself.

local targets = {30, 90, 150, 60}
local dwell = 1.5      -- seconds of playback between transitions
local interval = 0.05  -- peak sampling period
local index = 0
local failed = false

local function fail(message)
    if failed then
        return
    end
    failed = true
    mp.msg.error("D3D12 hdr-peak: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function mark(message)
    mp.msg.warn("D3D12 hdr-peak: " .. message)
end

local function sample()
    if failed then
        return
    end
    local avg = mp.get_property_number("video-out-params/avg-pq-y")
    local max = mp.get_property_number("video-out-params/max-pq-y")
    if avg and max then
        mark(string.format("sample t=%.3f avg=%.5f max=%.5f",
                           mp.get_time(), avg, max))
    end
    mp.add_timeout(interval, sample)
end

local function next_seek()
    if failed then
        return
    end
    index = index + 1
    if index > #targets then
        mark("completed")
        mp.commandv("quit", "0")
        return
    end
    local target = targets[index]
    mark(string.format("seek %d to %.1f s at t=%.3f", index, target,
                       mp.get_time()))
    -- Keyframe seeks: an exact seek on an 8K AV1 fixture decodes the whole GOP
    -- and can take longer than the dwell, which would leave the segment with
    -- no new frames to measure at all.
    mp.commandv("seek", tostring(target), "absolute+keyframes")
    mp.add_timeout(dwell, next_seek)
end

local function start()
    -- "gamma" is the transfer characteristic of the renderer's input.
    local transfer = mp.get_property("video-out-params/gamma")
    if transfer ~= "pq" and transfer ~= "hlg" then
        fail(string.format(
            "renderer input is not HDR (gamma=%s); peak detection would " ..
            "never run", tostring(transfer)))
        return
    end
    if not mp.get_property_number("video-out-params/avg-pq-y") then
        fail("no detected peak after " .. dwell .. " s of playback")
        return
    end
    sample()
    next_seek()
end

mp.register_event("file-loaded", function()
    -- Let the initial prime settle before the first seek, so the log carries
    -- one prime for playback start plus one per seek.
    mp.add_timeout(dwell, start)
end)
