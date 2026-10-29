-- Managed VRR must suspend itself while playback is paused, and come back on
-- resume.
--
-- A paused frame has no cadence to declare, so the state machine drops out
-- of tearing presentation on pause. (Keeping the panel off its VRR floor
-- while paused is --d3d12-vrr-pause-refresh's job: driver VRR follows
-- synchronized presents too.) The catch it guards against: that decision
-- lives in the per-present state machine, and a paused player may never
-- present again, so pausing has to force one last present for the
-- suspension to reach the display at all.
--
-- Driven by TOOLS/d3d12-acceptance.py; this script exits mpv itself.

local play = 1.5    -- seconds of playback before pausing
local hold = 1.5    -- seconds held paused before the state is checked
local settle = 1.0  -- seconds of playback after resuming
local failed = false
local started = false

local function fail(message)
    if failed then
        return
    end
    failed = true
    mp.msg.error("D3D12 VRR pause: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function mark(message)
    mp.msg.warn("D3D12 VRR pause: " .. message)
end

local function vrr()
    return mp.get_property_bool("display-vrr-active", false)
end

local function finish()
    if failed then
        return
    end
    if not vrr() then
        return fail("VRR did not re-engage after resuming")
    end
    mark("PASS re-engaged after resume")
    mp.commandv("quit", "0")
end

local function unpause()
    if failed then
        return
    end
    if vrr() then
        return fail("VRR still engaged after " .. hold ..
                    " s paused; the panel is left on the declared grid with "
                    .. "nothing presenting")
    end
    mark("suspended while paused, resuming")
    mp.set_property_bool("pause", false)
    mp.add_timeout(settle, finish)
end

local function pause()
    if failed then
        return
    end
    if not vrr() then
        -- Not a VRR run (no tear-capable swapchain, ineligible display):
        -- there is nothing to suspend, so there is nothing to test.
        mark("SKIP VRR never engaged")
        return mp.commandv("quit", "0")
    end
    mark("engaged, pausing")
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
