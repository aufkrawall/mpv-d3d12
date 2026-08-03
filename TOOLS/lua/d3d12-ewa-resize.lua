-- Exercise EWA window resize while playing and while paused, and verify that
-- no render passes are recompiled during the resize steps. Driven by
-- TOOLS/d3d12-acceptance.py; exits mpv itself.

local started = false
local finished = false
local initial_window_scale = nil

local function fail(message)
    mp.msg.error("D3D12 ewa resize: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function mark(message)
    mp.msg.warn("D3D12 ewa resize: " .. message)
end

local function later(delay, callback)
    mp.add_timeout(delay, function()
        local ok, err = pcall(callback)
        if not ok then
            fail(tostring(err))
        end
    end)
end

local function set_checked(name, value, delay, label, next_step)
    local ok, err = pcall(mp.set_property_native, name, value)
    if not ok then
        fail(string.format("cannot set %s: %s", name, tostring(err)))
        return
    end
    later(delay, function()
        local actual = mp.get_property_native(name)
        local equal = actual == value
        if type(value) == "number" and type(actual) == "number" then
            equal = math.abs(actual - value) < 0.05
        end
        if not equal then
            fail(string.format("%s did not settle (wanted %s, got %s)",
                name, tostring(value), tostring(actual)))
            return
        end
        mark(label)
        next_step()
    end)
end

local function finish()
    finished = true
    mark("completed")
    mp.commandv("quit", "0")
end

local function paused_steps()
    mark("paused start")
    set_checked("current-window-scale", initial_window_scale * 1.25, 0.3,
                "paused ok", finish)
end

local function pause_and_resize()
    set_checked("pause", true, 0.25, "pause reached", paused_steps)
end

local function playing_steps()
    mark("playing start")
    set_checked("current-window-scale", initial_window_scale * 0.65, 0.3,
                "playing step 1 ok",
    function()
        set_checked("current-window-scale", initial_window_scale * 0.85, 0.3,
                    "playing step 2 ok",
        function()
            set_checked("current-window-scale", initial_window_scale * 1.15, 0.3,
                        "playing ok", pause_and_resize)
        end)
    end)
end

local function begin()
    if started then
        return
    end
    started = true
    initial_window_scale = mp.get_property_native("current-window-scale")
    if type(initial_window_scale) ~= "number" or initial_window_scale <= 0 then
        fail("cannot determine initial current-window-scale")
        return
    end
    playing_steps()
end

local function wait_for_first_frame(callback)
    -- `video-pts` was removed; `playback-time` tracks the video position
    -- with --audio=no and becomes non-nil once the first frame is shown.
    if mp.get_property_number("playback-time") ~= nil then
        -- Give the initial EWA pass compile (and the first presented frame)
        -- time to finish before the measured resize window starts.
        later(0.5, callback)
        return
    end
    mp.add_timeout(0.05, function()
        wait_for_first_frame(callback)
    end)
end

mp.register_event("file-loaded", function()
    wait_for_first_frame(begin)
end)

-- Hard self-termination: a broken step must not be able to stall the
-- acceptance suite until the external per-case timeout kicks in.
mp.add_timeout(45, function()
    if not finished then
        fail("timeout: resize steps did not complete in 45 s")
    end
end)
