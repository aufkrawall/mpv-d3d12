-- Keep mpv's built-in stats overlay enabled during D3D12 acceptance runs.
-- The overlay is deliberately part of the measured renderer workload.

local mp = require "mp"

local requested = false
local visible = false
local missing_polls = 0
local failed = false

local function contains_overlay(value, depth)
    depth = depth or 0
    if depth > 12 then
        return false
    end
    if type(value) == "string" then
        return value:lower():find("overlay", 1, true) ~= nil
    end
    if type(value) ~= "table" then
        return false
    end
    for key, child in pairs(value) do
        if contains_overlay(key, depth + 1) or
           contains_overlay(child, depth + 1) then
            return true
        end
    end
    return false
end

local function request_overlay()
    if requested then
        return
    end
    requested = true
    mp.commandv("script-binding", "stats/display-stats-toggle")
end

local function overlay_active()
    local passes = mp.get_property_native("vo-passes")
    if contains_overlay(passes) then
        return true
    end
    -- vo=gpu exposes its OSD composite as a generic "drawing osd" pass,
    -- while gpu-next names the same workload "overlay". The acceptance
    -- helper explicitly enables stats.lua, so this is the legacy renderer's
    -- equivalent visibility marker.
    if mp.get_property("current-vo") == "gpu" then
        local function contains_osd(value, depth)
            depth = depth or 0
            if depth > 12 then
                return false
            end
            if type(value) == "string" then
                return value:lower():find("drawing osd", 1, true) ~= nil
            end
            if type(value) ~= "table" then
                return false
            end
            for key, child in pairs(value) do
                if contains_osd(key, depth + 1) or
                   contains_osd(child, depth + 1) then
                    return true
                end
            end
            return false
        end
        return contains_osd(passes)
    end
    return false
end

local function poll_overlay()
    if not requested then
        return
    end
    local active = overlay_active()
    if active then
        missing_polls = 0
        if not visible then
            visible = true
            mp.msg.info("D3D12 stats overlay: visible")
        end
        return
    end

    if visible then
        missing_polls = missing_polls + 1
        if missing_polls >= 10 and not failed then
            failed = true
            mp.msg.error("D3D12 stats overlay: FAIL disappeared during playback")
        end
    end
end

-- A short delay lets all built-in scripts, including stats.lua, register their
-- script bindings before this acceptance helper invokes one of them.
mp.add_timeout(0.05, request_overlay)
mp.add_periodic_timer(0.1, poll_overlay)

mp.register_event("shutdown", function()
    if not visible and not failed then
        mp.msg.error("D3D12 stats overlay: FAIL never became visible")
    end
end)
