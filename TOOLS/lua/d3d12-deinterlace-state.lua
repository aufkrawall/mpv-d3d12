-- User-run acceptance driver for automatic-deinterlacer mode/parity drains.
-- Production log markers prove recreation/release; this script proves the
-- runtime changes and enough distinct input frames were actually driven.
local opts = {action = "auto-release"}
require("mp.options").read_options(opts, "d3d12-deinterlace-state")

local steps = {
    ["auto-release"] = {
        {after = 12, property = "deinterlace", value = "auto",
         marker = "auto requested below threshold"},
        {after = 130, marker = "completed progressive release"},
    },
    ["parity-mode"] = {
        {after = 12, property = "deinterlace-field-parity", value = "tff",
         marker = "parity requested"},
        {after = 12, property = "deinterlace", value = "auto",
         marker = "auto requested"},
        {after = 12, property = "deinterlace", value = "no",
         marker = "disable requested"},
        {after = 12, property = "deinterlace", value = "auto",
         marker = "flagged re-entry requested"},
        {after = 12, marker = "completed parity/mode sequence"},
    },
    ["pool-toggle"] = {
        {after = 40, property = "deinterlace", value = "no",
         marker = "pool filter removed requested"},
        {after = 12, property = "deinterlace", value = "yes",
         marker = "pool filter reinserted requested"},
        {after = 40, marker = "completed pool toggle"},
    },
}

local sequence = assert(steps[opts.action], "unknown deinterlace state action")
local phase = 1
local seen = 0
local last_time
local ready = false

mp.register_event("playback-restart", function()
    phase = 1
    seen = 0
    last_time = nil
    ready = true
end)

mp.observe_property("time-pos", "number", function(_, value)
    if not ready or not value or value == last_time or phase > #sequence then
        return
    end
    last_time = value
    seen = seen + 1
    local step = sequence[phase]
    if seen < step.after then
        return
    end

    seen = 0
    if step.property then
        mp.set_property(step.property, step.value)
    end
    mp.msg.warn("D3D12 deinterlace state: " .. step.marker)
    phase = phase + 1
    if phase > #sequence then
        mp.commandv("quit", "0")
    end
end)
