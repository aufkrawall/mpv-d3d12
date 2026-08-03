-- Exercise renderer, decoder, window, and swapchain lifecycle transitions.
-- This script is driven by TOOLS/d3d12-acceptance.py and exits mpv itself.

local seek_seen = false
local started = false
local initial_window_scale = nil

local function fail(message)
    mp.msg.error("D3D12 lifecycle: FAIL " .. message)
    mp.commandv("quit", "2")
end

local function mark(message)
    mp.msg.warn("D3D12 lifecycle: " .. message)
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
    mark("completed")
    mp.commandv("quit", "0")
end

local function restore_output_format()
    set_checked("d3d12-output-format", "rgba8", 0.75,
        "swapchain/device recreation rgba8 ok", finish)
end

local function change_output_format()
    -- D3D12 output options carry UPDATE_VO. Changing one destroys and recreates
    -- the renderer, rebuilds the D3D12VA device binding, and queues an exact
    -- decoder seek. This is the most useful automated flush/reinit regression.
    set_checked("d3d12-output-format", "bgra8", 0.75,
        "swapchain/device recreation bgra8 ok", restore_output_format)
end

local function leave_fullscreen()
    set_checked("fullscreen", false, 0.5, "leave fullscreen ok",
                change_output_format)
end

local function enter_fullscreen()
    set_checked("fullscreen", true, 0.5, "enter fullscreen ok",
                leave_fullscreen)
end

local function restore_window()
    set_checked("window-minimized", false, 0.4, "restore window ok",
                enter_fullscreen)
end

local function minimize_window()
    -- The acceptance wrapper may start mpv with --window-minimized=yes (the
    -- non-activating first show used to relocate the window to the test
    -- virtual desktop without stealing focus), so force a real transition:
    -- set false first, then true. Otherwise the property is already true and
    -- the real Win32 minimize would never be exercised.
    set_checked("window-minimized", false, 0.15, "window pre-restore ok",
                function()
                    set_checked("window-minimized", true, 0.4,
                                "minimize window ok", restore_window)
                end)
end

local function restore_scale()
    set_checked("current-window-scale", initial_window_scale, 0.35,
                "resize restore ok",
                minimize_window)
end

local function enlarge_window()
    -- Enlarge relative to the shrunken size while remaining below the initial
    -- Windows-constrained size. This also works when an 8K source is already
    -- fitted to a 4K monitor and absolute scales such as 0.75 are impossible.
    set_checked("current-window-scale", initial_window_scale * 0.82, 0.35,
                "resize enlarge ok",
                restore_scale)
end

local function shrink_window()
    initial_window_scale = mp.get_property_native("current-window-scale")
    if type(initial_window_scale) ~= "number" or initial_window_scale <= 0 then
        fail("cannot determine initial current-window-scale")
        return
    end
    set_checked("current-window-scale", initial_window_scale * 0.65, 0.35,
                "resize shrink ok",
                enlarge_window)
end

local function verify_seek()
    if not seek_seen then
        fail("exact seek/decoder flush event was not observed")
        return
    end
    mark("exact seek/decoder flush ok")
    shrink_window()
end

local function seek_to_start()
    seek_seen = false
    local ok, err = pcall(mp.commandv, "seek", "0", "absolute+exact")
    if not ok then
        fail("exact seek failed: " .. tostring(err))
        return
    end
    later(0.5, verify_seek)
end

local function resume_playback()
    set_checked("pause", false, 0.2, "resume ok", seek_to_start)
end

local function begin()
    if started then
        return
    end
    started = true
    set_checked("pause", true, 0.2, "pause ok", resume_playback)
end

mp.register_event("seek", function()
    seek_seen = true
end)

mp.register_event("file-loaded", function()
    later(0.25, begin)
end)
