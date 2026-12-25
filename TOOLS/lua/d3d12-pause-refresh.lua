-- Pause until paused refresh is running, then resume.
--
-- A variable-refresh panel refreshes when a frame arrives, also at sync
-- interval 1, so a paused player that stops presenting drops the panel (and
-- the desktop) to its VRR floor. With --d3d12-vrr-pause-refresh the VO keeps
-- re-presenting the current frame on every refresh while paused. The VO logs
-- the start, the rate after a number of presents, and the end;
-- TOOLS/d3d12-acceptance.py checks those lines.

package.path = debug.getinfo(1, "S").source:match("^@(.*[/\\])") ..
               "?.lua;" .. package.path
local test = require("d3d12-test-steps").new("D3D12 pause refresh")

local opts = {
    expect = true,  -- whether it should be running while paused
    hold = 0,       -- stay paused for this much longer (seconds), to measure
}
require("mp.options").read_options(opts, "d3d12-pause-refresh")

local wanted = opts.expect and "Paused refresh: running after"
                            or "D3D12 paused refresh: off"
local seen = false

mp.register_event("log-message", function(event)
    seen = seen or event.text:find(wanted, 1, true) ~= nil
end)

test.frames(24, function()
    mp.enable_messages("v")
    test.mark("pausing")
    test.set("pause", true, function()
        test.wait(wanted, function() return seen end, function()
            -- If it is off there is nothing to wait for. Any present in this time
            -- is a failure, and none is what it should be on a slow machine too.
            mp.add_timeout(opts.expect and opts.hold or 1, function()
                test.mark("resuming")
                test.set("pause", false, function()
                    test.frames(12, function()
                        test.mark("done")
                    end)
                end)
            end)
        end)
    end)
end)
