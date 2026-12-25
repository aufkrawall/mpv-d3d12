-- Shared by the scripts that TOOLS/d3d12-acceptance.py runs. Load it with:
--   package.path = debug.getinfo(1, "S").source:match("^@(.*[/\\])") ..
--                  "?.lua;" .. package.path
--
-- Each step waits for something to happen instead of for a fixed time, so the tests
-- do not depend on the speed of the machine. The scripts do not quit after the last
-- step either, the harness does that when it has seen everything it needs.

local M = {}

-- Only ends tests that hang.
local HANG_LIMIT = 300

function M.new(name)
    local self = {failed = false}
    local shown = 0
    local last_time

    function self.mark(message)
        mp.msg.warn(name .. ": " .. message)
    end

    function self.fail(message)
        if self.failed then
            return
        end
        self.failed = true
        mp.msg.error(name .. ": FAIL " .. message)
        mp.commandv("quit", "2")
    end

    -- Call `next_step` once `condition` returns true.
    function self.wait(what, condition, next_step)
        local start = mp.get_time()
        local timer
        local function check()
            local ok, result = pcall(condition)
            if self.failed then
                timer:kill()
            elseif not ok then
                timer:kill()
                self.fail(tostring(result))
            elseif result then
                timer:kill()
                ok, result = pcall(next_step)
                if not ok then
                    self.fail(tostring(result))
                end
            elseif mp.get_time() - start > HANG_LIMIT then
                timer:kill()
                self.fail("waited too long for: " .. what)
            end
        end
        timer = mp.add_periodic_timer(0.02, check)
    end

    -- Wait until playback has shown this many more frames.
    function self.frames(count, next_step)
        local target = shown + count
        self.wait(count .. " more frames", function()
            return shown >= target
        end, next_step)
    end

    -- Set a property and wait until it has the value.
    function self.set(property, value, next_step)
        local ok, err = pcall(mp.set_property_native, property, value)
        if not ok then
            return self.fail(string.format("cannot set %s: %s", property,
                                           tostring(err)))
        end
        self.wait(property .. " = " .. tostring(value), function()
            local actual = mp.get_property_native(property)
            if type(value) == "number" and type(actual) == "number" then
                return math.abs(actual - value) < 0.05
            end
            return actual == value
        end, next_step)
    end

    mp.observe_property("time-pos", "number", function(_, value)
        if value and value ~= last_time then
            last_time = value
            shown = shown + 1
        end
    end)

    return self
end

return M
