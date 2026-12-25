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
-- Driven by TOOLS/d3d12-acceptance.py.

package.path = debug.getinfo(1, "S").source:match("^@(.*[/\\])") ..
               "?.lua;" .. package.path
local test = require("d3d12-test-steps").new("D3D12 VRR pause")

local function vrr()
    return mp.get_property_bool("display-vrr-active", false)
end

test.wait("VRR to engage", vrr, function()
    test.mark("engaged, pausing")
    test.set("pause", true, function()
        test.wait("VRR to suspend while paused", function()
            return not vrr()
        end, function()
            test.mark("suspended while paused, resuming")
            test.set("pause", false, function()
                test.wait("VRR to engage again", vrr, function()
                    test.mark("completed")
                end)
            end)
        end)
    end)
end)
