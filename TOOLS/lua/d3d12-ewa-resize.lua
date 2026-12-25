-- Exercise EWA window resize while playing and while paused, and verify that
-- no render passes are recompiled for a new size. Driven by
-- TOOLS/d3d12-acceptance.py, which ignores what is compiled for the first resize in
-- each of the two states.

package.path = debug.getinfo(1, "S").source:match("^@(.*[/\\])") ..
               "?.lua;" .. package.path
local test = require("d3d12-test-steps").new("D3D12 ewa resize")

local initial_window_scale
local restarts = 0
mp.register_event("playback-restart", function() restarts = restarts + 1 end)

local function playing_step(scale, label, next_step)
    test.set("current-window-scale", initial_window_scale * scale, function()
        test.frames(8, function()
            test.mark(label .. " ok")
            next_step()
        end)
    end)
end

local function paused_step(scale, label, next_step)
    test.set("current-window-scale", initial_window_scale * scale, function()
        -- Shows another frame without leaving the paused state.
        local old = restarts
        mp.commandv("seek", tostring(scale), "absolute+exact")
        test.wait("the paused seek", function()
            return restarts > old
        end, function()
            test.mark(label .. " ok")
            next_step()
        end)
    end)
end

-- The initial passes are compiled for the first frames.
test.frames(12, function()
    initial_window_scale = mp.get_property_native("current-window-scale")
    if type(initial_window_scale) ~= "number" or initial_window_scale <= 0 then
        return test.fail("cannot determine initial current-window-scale")
    end
    playing_step(0.65, "playing step 1", function()
        playing_step(0.85, "playing step 2", function()
            playing_step(1.15, "playing", function()
                test.set("pause", true, function()
                    paused_step(0.9, "paused step 1", function()
                        paused_step(0.7, "paused step 2", function()
                            paused_step(1.25, "paused", function()
                                test.mark("completed")
                            end)
                        end)
                    end)
                end)
            end)
        end)
    end)
end)
