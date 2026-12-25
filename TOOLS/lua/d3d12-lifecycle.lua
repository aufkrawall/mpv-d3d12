-- Exercise renderer, decoder, window, and swapchain lifecycle transitions.
-- This script is driven by TOOLS/d3d12-acceptance.py.

package.path = debug.getinfo(1, "S").source:match("^@(.*[/\\])") ..
               "?.lua;" .. package.path
local test = require("d3d12-test-steps").new("D3D12 lifecycle")

local seeks, restarts = 0, 0
mp.register_event("seek", function() seeks = seeks + 1 end)
mp.register_event("playback-restart", function() restarts = restarts + 1 end)

-- Set the property, and show some frames with it before the next step.
local function change(property, value, label, next_step, frames)
    test.set(property, value, function()
        test.frames(frames or 6, function()
            test.mark(label .. " ok")
            next_step()
        end)
    end)
end

local function output_format()
    -- D3D12 output options carry UPDATE_VO. Changing one destroys and recreates
    -- the renderer, rebuilds the D3D12VA device binding, and queues an exact
    -- decoder seek. This is the most useful automated flush/reinit regression.
    change("d3d12-output-format", "bgra8", "swapchain/device recreation bgra8",
    function()
        change("d3d12-output-format", "rgba8", "swapchain/device recreation rgba8",
        function()
            test.mark("completed")
        end, 12)
    end, 12)
end

local function window_state()
    -- mpv starts with a normal activated window (no wrapper), so setting
    -- true drives a real Win32 minimize.
    change("window-minimized", true, "minimize window", function()
        change("window-minimized", false, "restore window", function()
            change("fullscreen", true, "enter fullscreen", function()
                change("fullscreen", false, "leave fullscreen", output_format)
            end)
        end)
    end)
end

local function resize()
    local scale = mp.get_property_native("current-window-scale")
    if type(scale) ~= "number" or scale <= 0 then
        return test.fail("cannot determine initial current-window-scale")
    end
    -- Enlarge relative to the shrunken size while remaining below the initial
    -- Windows-constrained size. This also works when an 8K source is already
    -- fitted to a 4K monitor and absolute scales such as 0.75 are impossible.
    change("current-window-scale", scale * 0.65, "resize shrink", function()
        change("current-window-scale", scale * 0.82, "resize enlarge", function()
            change("current-window-scale", scale, "resize restore", window_state)
        end)
    end)
end

local function seek()
    local old_seeks, old_restarts = seeks, restarts
    local ok, err = pcall(mp.commandv, "seek", "0", "absolute+exact")
    if not ok then
        return test.fail("exact seek failed: " .. tostring(err))
    end
    test.wait("the exact seek", function()
        return seeks > old_seeks and restarts > old_restarts
    end, function()
        test.mark("exact seek/decoder flush ok")
        resize()
    end)
end

test.frames(6, function()
    test.set("pause", true, function()
        test.mark("pause ok")
        change("pause", false, "resume", seek)
    end)
end)
