-- Fixed-size D3D12 acceptance overlay.
--
-- The built-in stats page is intentionally not used here: its changing line
-- layout reallocates a very large OSD texture while an 8K video is playing.
-- This overlay keeps a stable, compact OSD message and still shows the
-- counters which decide the acceptance (including delayed and mistimed
-- frames).

local mp = require "mp"
local utils = require "mp.utils"

local opts = {
    frames = 0,      -- report when this many frames have been shown
    stop_file = "",  -- quit once this file exists
}
require("mp.options").read_options(opts, "d3d12-stats-overlay")

local requested = false
local visible = false
local missing = 0       -- polls without the overlay, see poll_overlay()
local shown = 0         -- frames
local checked = 0       -- value of `shown` at the last poll
local failed = false
local fast_timer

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

local function integer_property(name)
    local value = mp.get_property_number(name, 0)
    if not value or value < 0 then
        return 0
    end
    return math.floor(value + 0.5)
end

local function sync_values()
    return (mp.get_property_number("display-fps", 0) or 0),
           (mp.get_property_number("estimated-display-fps", 0) or 0),
           (mp.get_property_number("vsync-jitter", 0) or 0)
end

local function vrr_state()
    -- display-fps reports the declared presentation rate while VRR is
    -- engaged (the d3d12 context retargets it), so the nominal column shows
    -- the VRR target instead of the panel maximum during playback.
    if mp.get_property_bool("display-vrr-active", false) then
        return "VRR on"
    end
    return "VRR off"
end

local function gpu_peak_ms()
    -- Peak single-pass time of the last fresh frame (nanoseconds in
    -- vo-passes). The busiest pass (typically the video pass) is the one
    -- that can push a 240 Hz frame over its ~4.17 ms budget.
    local passes = mp.get_property_native("vo-passes")
    local peak = 0
    local function scan(value)
        if type(value) == "table" then
            if type(value.peak) == "number" and value.peak > peak then
                peak = value.peak
            end
            for _, child in pairs(value) do
                scan(child)
            end
        end
    end
    scan(passes)
    return peak / 1e6
end

local function sync_line()
    local nominal, estimated, jitter = sync_values()
    return string.format(
        "Sync nominal %7.2f Hz  est %7.2f Hz  jitter %.4f  GPU peak %5.2f ms  %s",
        nominal, estimated, jitter, gpu_peak_ms(), vrr_state())
end

local function draw_overlay()
    -- Fixed-width fields keep the message dimensions stable as counters grow.
    -- This is deliberately readable at both 720p and 8K output sizes.
    local text = string.format(
        "D3D12 TEST  |  Delayed %06d  Mistimed %06d\n" ..
        "Output drop %06d  Decoder drop %06d\n" ..
        "%s",
        integer_property("vo-delayed-frame-count"),
        integer_property("mistimed-frame-count"),
        integer_property("frame-drop-count"),
        integer_property("decoder-frame-drop-count"),
        sync_line())
    -- Log the measured vs. reported refresh rate once per second so the
    -- acceptance harness can verify the display-sync clock converged to the
    -- real rate even when --display-fps-override is deliberately wrong.
    local nominal, estimated, jitter = sync_values()
    mp.msg.info(string.format(
        "D3D12 sync: nominal %.3f Hz, estimated %.3f Hz, jitter %.4f, "
        .. "gpu peak %.2f ms, %s, delayed %d, mistimed %d, output drops %d",
        nominal, estimated, jitter, gpu_peak_ms(), vrr_state(),
        integer_property("vo-delayed-frame-count"),
        integer_property("mistimed-frame-count"),
        integer_property("frame-drop-count")))
    -- Use the normal OSD message path so the renderer can reuse its compact
    -- glyph atlas; ASS canvases spanning the full 8K surface trigger a very
    -- expensive one-off shader compile on some D3D12 drivers.
    -- A one-second cadence avoids repeatedly rebuilding the OSD glyph upload.
    -- The message stays until the next one replaces it, however late that is.
    mp.osd_message(text, 3600)
end

local function request_overlay()
    if requested then
        return
    end
    requested = true
    draw_overlay()
end

local function overlay_active()
    local passes = mp.get_property_native("vo-passes")
    if contains_overlay(passes) then
        return true
    end
    -- vo=gpu exposes its OSD composite as a generic "drawing osd" pass.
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
        end
        return contains_osd(passes)
    end
    return false
end

local function poll_overlay()
    if not requested then
        return
    end
    draw_overlay()
    local active = overlay_active()
    -- Without a new frame since the last poll, this one says nothing new.
    local new_frame = shown ~= checked
    checked = shown
    if active then
        missing = 0
        if not visible then
            visible = true
            mp.msg.info("D3D12 stats overlay: visible")
            -- Hardware-decoded 8K streams can take several frames to expose
            -- their first vo-passes snapshot. Probe quickly only until the
            -- overlay is confirmed; steady-state playback stays on the
            -- one-second, low-overhead refresh below.
            if fast_timer then
                fast_timer:kill()
                fast_timer = nil
            end
        end
        return
    end

    if visible and new_frame then
        missing = missing + 1
        if missing >= 10 and not failed then
            failed = true
            mp.msg.error("D3D12 stats overlay: FAIL disappeared during playback")
        end
    end
end

mp.add_timeout(0.05, request_overlay)
-- Short functional acceptance cases may finish before the regular one-second
-- refresh. Keep a temporary fast probe for startup; it is killed as soon as
-- the overlay appears and therefore does not affect the measured steady state.
fast_timer = mp.add_periodic_timer(0.2, poll_overlay)
mp.add_periodic_timer(1, poll_overlay)

-- The harness ends the test with the file as soon as the log has all that it needs.
local last_time
mp.observe_property("time-pos", "number", function(_, value)
    if not value or value == last_time then
        return
    end
    last_time = value
    shown = shown + 1
    if shown == opts.frames then
        mp.msg.warn("D3D12 acceptance: " .. shown .. " frames shown")
    end
end)
if opts.stop_file ~= "" then
    mp.add_periodic_timer(0.05, function()
        if utils.file_info(opts.stop_file) then
            mp.commandv("quit", "0")
        end
    end)
end

mp.register_event("shutdown", function()
    if not visible and not failed then
        mp.msg.error("D3D12 stats overlay: FAIL never became visible")
    end
end)
