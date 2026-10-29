-- Pause long enough for paused refresh to show its cadence, then resume.
--
-- A variable-refresh panel refreshes when a frame arrives, also at sync
-- interval 1, so a paused player that stops presenting drops the panel (and
-- the desktop) to its VRR floor. With --d3d12-vrr-pause-refresh the VO keeps
-- re-presenting the current frame on every refresh while paused. The VO logs
-- the start and, on resume, the reached cadence; TOOLS/d3d12-acceptance.py
-- checks those lines. This script only drives the pause/resume sequence and
-- exits mpv itself.

local play = 1.5    -- seconds of playback before pausing
local hold = 2.0    -- seconds held paused
local settle = 1.0  -- seconds of playback after resuming
local started = false

local function mark(message)
    mp.msg.warn("D3D12 pause refresh: " .. message)
end

local function finish()
    mark("done")
    mp.commandv("quit", "0")
end

local function unpause()
    mark("resuming")
    mp.set_property_bool("pause", false)
    mp.add_timeout(settle, finish)
end

local function pause()
    mark("pausing")
    mp.set_property_bool("pause", true)
    mp.add_timeout(hold, unpause)
end

mp.register_event("playback-restart", function()
    -- The resume in unpause() produces another one of these; only the first
    -- starts the sequence.
    if started then
        return
    end
    started = true
    mp.add_timeout(play, pause)
end)
