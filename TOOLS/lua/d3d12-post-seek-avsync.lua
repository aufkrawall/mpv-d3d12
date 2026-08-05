-- After an exact seek, audio must start at the seek target - not at the
-- position the demuxer landed on.
--
-- The demuxer seeks to the keyframe before the target, so on a long-GOP source
-- the audio packets it hands out start up to a whole GOP early. mpv trims them
-- to the video position (player/audio.c get_sync_pts() -> ao_c->start_pts ->
-- mp_aframe_clip_timestamps()). If that trim is skipped, audio plays from the
-- keyframe while video starts at the target, and display sync answers the
-- resulting A/V difference by repeating every frame up to 10 times
-- (player/video.c drop_repeat) - seconds of slow motion after the seek.
--
-- Each target is probed twice: a keyframe seek shows where the demuxer lands
-- (so the case can prove it exercised a real GOP distance), then the exact seek
-- to the same target is the measurement.
--
-- Driven by TOOLS/d3d12-acceptance.py; this script exits mpv itself.

local fractions = {0.20, 0.45, 0.70}
local dwell = 1.2      -- seconds of playback sampled after each exact seek
local probe_dwell = 0.4
local interval = 0.05  -- A/V sampling period
local index = 0
local target = nil
local phase = nil      -- "probe" | "measure"
local sampling = false
local started = false
local failed = false

local function fail(message)
    if failed then
        return
    end
    failed = true
    mp.msg.error("D3D12 post-seek-avsync: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function mark(message)
    mp.msg.warn("D3D12 post-seek-avsync: " .. message)
end

local function sample()
    if failed or not sampling then
        return
    end
    local apts = mp.get_property_number("audio-pts")
    local tpos = mp.get_property_number("time-pos")
    local avs = mp.get_property_number("avsync")
    if apts and tpos and avs then
        mark(string.format("sample seek=%d target=%.3f apts=%.3f tpos=%.3f "
                           .. "avsync=%.4f", index, target, apts, tpos, avs))
    end
    mp.add_timeout(interval, sample)
end

local function next_target()
    if failed then
        return
    end
    sampling = false
    index = index + 1
    if index > #fractions then
        mark("completed")
        mp.commandv("quit", "0")
        return
    end
    if index == 1 and mp.get_property_number("audio-pts") == nil then
        fail("no audio is playing; the A/V start invariant cannot be " ..
             "measured without an audio track and an audio device")
        return
    end
    local duration = mp.get_property_number("duration")
    target = duration * fractions[index]
    phase = "probe"
    mark(string.format("seek %d probe target=%.3f", index, target))
    mp.commandv("seek", tostring(target), "absolute+keyframes")
end

local function measure()
    if failed then
        return
    end
    phase = "measure"
    mark(string.format("seek %d exact target=%.3f", index, target))
    mp.commandv("seek", tostring(target), "absolute+exact")
end

mp.register_event("playback-restart", function()
    if failed or not started then
        return
    end
    if phase == "probe" then
        local landed = mp.get_property_number("time-pos")
        if landed then
            mark(string.format("landed seek=%d target=%.3f keyframe=%.3f "
                               .. "gop=%.3f", index, target, landed,
                               target - landed))
        end
        -- Play a moment from the keyframe position so the exact seek that
        -- follows starts from a settled state rather than mid-restart.
        mp.add_timeout(probe_dwell, measure)
    elseif phase == "measure" then
        sampling = true
        sample()
        mp.add_timeout(dwell, next_target)
    end
end)

mp.register_event("file-loaded", function()
    local duration = mp.get_property_number("duration")
    if not duration or duration < 30 then
        fail(string.format("fixture is too short (%s s); need at least 30 s " ..
                           "to place seek targets",
                           duration and string.format("%.1f", duration) or "?"))
        return
    end
    started = true
    mp.add_timeout(dwell, next_target)
end)
