-- Collect reproducible D3D12 acceptance metrics without changing playback.
-- Usage is documented in DOCS/d3d12.md.

local mp = require "mp"
local utils = require "mp.utils"

local opts = {
    output = "d3d12-benchmark.json",
    warmup = 5,
    -- Optional measured duration after warm-up. The acceptance driver uses
    -- this instead of mpv's per-file --length so looping short clips still
    -- terminates after deterministic wall time.
    duration = 0,
}
require "mp.options".read_options(opts, "d3d12-benchmark")

local first_frame_time
local written = false
local metadata = {}
local timing_pipelines = {fresh = {}, redraw = {}}
local timing_history_baselined = false
local timing_history_gaps = 0
local timing_poll_index = 0
local last_metadata_time
local counter_baseline
local counter_last
local counter_totals
local counter_properties_valid = true
local invalid_counter_properties = {}
local stats_overlay_seen = false
local stats_overlay_samples = 0
local stats_overlay_missing_polls = 0

local function percentile(sorted, fraction)
    if #sorted == 0 then
        return 0
    end
    local index = math.max(1, math.ceil(#sorted * fraction))
    return sorted[index]
end

local function option(name)
    return mp.get_property("options/" .. name)
end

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

local function overlay_active()
    local passes = mp.get_property_native("vo-passes")
    if contains_overlay(passes) then
        return true
    end
    if mp.get_property("current-vo") ~= "gpu" then
        return false
    end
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

local function source_has_audio_track()
    local tracks = mp.get_property_native("track-list")
    if type(tracks) ~= "table" then
        return nil
    end
    for _, track in ipairs(tracks) do
        if track.type == "audio" then
            return true
        end
    end
    return false
end

local function stable_pass_description(description)
    description = description or "unknown"
    -- Peak detection deliberately changes the source luminance used by the
    -- tone mapper. libplacebo includes both luminance values in the human
    -- readable shader description even though this is still the same cached
    -- dispatch and timing ring. Keep meaningful numeric descriptions (frame
    -- mixer size, dither depth, blur pass number) intact and normalize only
    -- this dynamic diagnostic suffix.
    return (description:gsub(
        "tone map %([^%)]* %-%> [^%)]*%)",
        "tone map (<dynamic luminance>)"))
end

local function capture_metadata()
    local fps = mp.get_property_number("container-fps", 0)
    if fps <= 0 then
        fps = mp.get_property_number("estimated-vf-fps", 0)
    end
    if fps <= 0 then
        fps = metadata.source_fps or 0
    end
    local display_fps = mp.get_property_number("estimated-display-fps", 0)
    if display_fps <= 0 then
        display_fps = metadata.display_fps or 0
    end
    local decoder_drops = mp.get_property_number("decoder-frame-drop-count", 0)
    local output_drops = mp.get_property_number("frame-drop-count", 0)
    local delayed_frames = mp.get_property_number("vo-delayed-frame-count", 0)
    local mistimed_frames = mp.get_property_number("mistimed-frame-count", 0)
    local audio_track_present = source_has_audio_track()
    if audio_track_present == nil then
        audio_track_present = metadata.audio_track_present
    end
    local audio_output = mp.get_property("current-ao")
    local audio_id = mp.get_property("aid")
    local audio_active = audio_output ~= nil and audio_output ~= "" and
                         audio_id ~= nil and audio_id ~= "no"
    metadata = {
        path = mp.get_property("path") or metadata.path,
        vo = mp.get_property("current-vo") or metadata.vo,
        hwdec = mp.get_property("hwdec-current") or metadata.hwdec,
        video_format = mp.get_property("video-format") or metadata.video_format,
        pixel_format = mp.get_property("video-params/pixelformat") or
                       metadata.pixel_format,
        hardware_pixel_format =
            mp.get_property("video-params/hw-pixelformat") or
            metadata.hardware_pixel_format,
        video_params = mp.get_property_native("video-params") or
                       metadata.video_params,
        audio_track_present = audio_track_present,
        audio_active = audio_active,
        audio_output = audio_output or metadata.audio_output,
        audio_params = mp.get_property_native("audio-params") or
                       metadata.audio_params,
        gpu_api = option("gpu-api") or metadata.gpu_api,
        gpu_context = option("gpu-context") or metadata.gpu_context,
        scale = option("scale") or metadata.scale,
        cscale = option("cscale") or metadata.cscale,
        dscale = option("dscale") or metadata.dscale,
        scale_antiring = option("scale-antiring") or metadata.scale_antiring,
        cscale_antiring = option("cscale-antiring") or metadata.cscale_antiring,
        dscale_antiring = option("dscale-antiring") or metadata.dscale_antiring,
        video_sync = option("video-sync") or metadata.video_sync,
        interpolation = option("interpolation") or metadata.interpolation,
        tscale = option("tscale") or metadata.tscale,
        tone_mapping = option("tone-mapping") or metadata.tone_mapping,
        peak_detect = option("hdr-compute-peak") or metadata.peak_detect,
        display_sync_active = mp.get_property_bool("display-sync-active", false),
        vsync_ratio = mp.get_property_number("vsync-ratio", 0),
        source_fps = fps,
        display_fps = display_fps,
        decoder_dropped_frames = math.max(
            decoder_drops, metadata.decoder_dropped_frames or 0),
        output_dropped_frames = math.max(
            output_drops, metadata.output_dropped_frames or 0),
        vo_delayed_frames = math.max(
            delayed_frames, metadata.vo_delayed_frames or 0),
        mistimed_frames = math.max(
            mistimed_frames, metadata.mistimed_frames or 0),
    }
end

local function history_overlap(previous, current)
    local maximum = math.min(#previous, #current)
    for overlap = maximum, 1, -1 do
        local matches = true
        local previous_start = #previous - overlap + 1
        for index = 1, overlap do
            if previous[previous_start + index - 1] ~= current[index] then
                matches = false
                break
            end
        end
        if matches then
            return overlap
        end
    end
    return 0
end

local function append_values(destination, source, first)
    for index = first, #source do
        destination[#destination + 1] = source[index]
    end
end

local function match_history_variant(variants, current)
    local best
    local best_overlap = 0
    for _, variant in ipairs(variants) do
        local overlap = history_overlap(variant.previous, current)
        if overlap > best_overlap then
            best = variant
            best_overlap = overlap
        end
    end
    return best, best_overlap
end

local function ingest_stage_history(stage, stage_passes, collect)
    local active = {}
    local signature_parts = {}
    for index, pass in ipairs(stage_passes or {}) do
        local description = stable_pass_description(pass.desc)
        signature_parts[#signature_parts + 1] =
            tostring(index) .. ":" .. description
        if type(pass.samples) == "table" and #pass.samples > 0 then
            active[#active + 1] = {
                index = index,
                description = description,
                current = pass.samples,
            }
        end
    end
    if #active == 0 then
        return
    end

    local signature = table.concat(signature_parts, " | ")
    local pipeline = timing_pipelines[stage][signature]
    if not pipeline then
        pipeline = {signature = signature, passes = {}}
        timing_pipelines[stage][signature] = pipeline
    end

    for _, pass in ipairs(active) do
        local key = tostring(pass.index) .. ":" .. pass.description
        local state = pipeline.passes[key]
        if not state then
            state = {
                index = pass.index,
                description = pass.description,
                variants = {},
                samples = {},
            }
            pipeline.passes[key] = state
        end

        -- libplacebo may alternate cached shaders that have the same textual
        -- description but different signatures (for example, frame mixers
        -- with different source counts). mpv's vo-passes property does not
        -- expose that signature, so identify variants by ring overlap.
        local variant, overlap = match_history_variant(state.variants,
                                                       pass.current)
        if variant then
            if collect then
                append_values(state.samples, pass.current, overlap + 1)
            end
            variant.previous = pass.current
            variant.last_seen = timing_poll_index
        else
            if #state.variants >= 64 and #pass.current == 256 then
                -- More than 64 simultaneously alternating variants is not a
                -- plausible steady-state renderer pipeline. Treat it as an
                -- overwritten history rather than silently inventing samples.
                timing_history_gaps = timing_history_gaps + 1
                if timing_history_gaps == 1 then
                    mp.msg.warn("D3D12 benchmark GPU timing history overflowed")
                end
                table.sort(state.variants, function(a, b)
                    return a.last_seen < b.last_seen
                end)
                state.variants[1] = {
                    previous = pass.current,
                    last_seen = timing_poll_index,
                }
            else
                state.variants[#state.variants + 1] = {
                    previous = pass.current,
                    last_seen = timing_poll_index,
                }
            end
        end
    end
end

local function update_timing_histories(collect)
    local passes = mp.get_property_native("vo-passes")
    if not passes or (not passes.fresh and not passes.redraw) then
        return false
    end
    timing_poll_index = timing_poll_index + 1
    ingest_stage_history("fresh", passes.fresh, collect)
    ingest_stage_history("redraw", passes.redraw, collect)
    return true
end

local function current_counters()
    local display_resample = option("video-sync") == "display-resample"
    -- Properties are not valid before a file is loaded (e.g. during the
    -- first poll with --warmup-seconds=0), so only mark counters invalid
    -- once playback is actually being measured.
    local loaded = mp.get_property("video-format") ~= nil
    counter_properties_valid = true
    local function counter(name, required)
        local value = mp.get_property_native(name)
        if type(value) == "number" then
            invalid_counter_properties[name] = nil
            return value
        end
        if required and loaded then
            counter_properties_valid = false
            if not invalid_counter_properties[name] then
                invalid_counter_properties[name] = true
                mp.msg.error("Required D3D12 benchmark counter unavailable: " ..
                             name)
            end
        end
        return 0
    end
    return {
        decoder = counter("decoder-frame-drop-count", true),
        output = counter("frame-drop-count", true),
        delayed = counter("vo-delayed-frame-count", true),
        mistimed = counter("mistimed-frame-count", display_resample),
    }
end

local counter_names = {"decoder", "output", "delayed", "mistimed"}

local function update_measured_counters()
    local current = current_counters()
    if not counter_last then
        counter_baseline = current
        counter_last = current
        counter_totals = {decoder = 0, output = 0, delayed = 0, mistimed = 0}
        return
    end
    for _, name in ipairs(counter_names) do
        local delta = current[name] >= counter_last[name] and
                      current[name] - counter_last[name] or current[name]
        counter_totals[name] = counter_totals[name] + delta
    end
    counter_last = current
end

local function record_timing_sample()
    local now = mp.get_time()
    if not last_metadata_time or now - last_metadata_time >= 0.5 then
        capture_metadata()
        last_metadata_time = now
    end
    if not first_frame_time then
        if not update_timing_histories(false) then
            return
        end
        first_frame_time = now
    end
    if now - first_frame_time < opts.warmup then
        update_timing_histories(false)
        return
    end
    stats_overlay_samples = stats_overlay_samples + 1
    if overlay_active() then
        stats_overlay_seen = true
    else
        stats_overlay_missing_polls = stats_overlay_missing_polls + 1
    end
    update_measured_counters()
    if not timing_history_baselined then
        -- Discard the complete rolling history at the warm-up boundary so
        -- shader compilation cannot leak into the measured interval.
        timing_pipelines = {fresh = {}, redraw = {}}
        timing_poll_index = 0
        update_timing_histories(false)
        timing_history_baselined = true
        return
    end
    update_timing_histories(true)
end

local function summarize(values)
    if #values == 0 then
        return nil
    end
    local sorted = {}
    local sum = 0
    for index, value in ipairs(values) do
        sorted[index] = value
        sum = sum + value
    end
    table.sort(sorted)
    return {
        average = sum / #sorted,
        p50 = percentile(sorted, 0.50),
        p95 = percentile(sorted, 0.95),
        p99 = percentile(sorted, 0.99),
        maximum = sorted[#sorted],
    }
end

local function combined_summary(fresh, redraw)
    if not fresh and not redraw then
        return nil
    end
    fresh = fresh or {average = 0, p50 = 0, p95 = 0, p99 = 0, maximum = 0}
    redraw = redraw or {average = 0, p50 = 0, p95 = 0, p99 = 0, maximum = 0}
    return {
        average = fresh.average + redraw.average,
        p50 = fresh.p50 + redraw.p50,
        p95 = fresh.p95 + redraw.p95,
        p99 = fresh.p99 + redraw.p99,
        maximum = fresh.maximum + redraw.maximum,
    }
end

local function maximum_summary(a, b)
    if not a then
        return b
    end
    if not b then
        return a
    end
    return {
        average = math.max(a.average, b.average),
        p50 = math.max(a.p50, b.p50),
        p95 = math.max(a.p95, b.p95),
        p99 = math.max(a.p99, b.p99),
        maximum = math.max(a.maximum, b.maximum),
    }
end

-- Timer queries from separate shader passes can become available on different
-- property reads, so their ring indices are not guaranteed to line up. Collect
-- each pass independently, sum its quantiles within one pipeline, then choose
-- the worst simultaneously active pipeline variant for the stage.
local function build_stage_report(stage)
    local pipeline_keys = {}
    for signature in pairs(timing_pipelines[stage]) do
        pipeline_keys[#pipeline_keys + 1] = signature
    end
    table.sort(pipeline_keys)

    local stage_summary
    local stage_sample_count = 0
    local pipeline_reports = {}
    local pass_reports = {}
    for pipeline_index, signature in ipairs(pipeline_keys) do
        local pipeline = timing_pipelines[stage][signature]
        local pass_keys = {}
        for key in pairs(pipeline.passes) do
            pass_keys[#pass_keys + 1] = key
        end
        table.sort(pass_keys)

        local pipeline_summary
        local pipeline_sample_count = 0
        local measured_passes = 0
        for _, key in ipairs(pass_keys) do
            local pass = pipeline.passes[key]
            local pass_summary = summarize(pass.samples)
            if pass_summary then
                measured_passes = measured_passes + 1
                pipeline_summary = combined_summary(pipeline_summary,
                                                    pass_summary)
                pipeline_sample_count = math.max(pipeline_sample_count,
                                                 #pass.samples)
                pass_reports[#pass_reports + 1] = {
                    stage = stage,
                    pipeline = pipeline_index,
                    index = pass.index,
                    description = pass.description,
                    sample_count = #pass.samples,
                    average_ns = pass_summary.average,
                    maximum_ns = pass_summary.maximum,
                    render_ns = pass_summary,
                }
            end
        end
        if pipeline_summary then
            stage_summary = maximum_summary(stage_summary, pipeline_summary)
            -- Different pipeline signatures within one stage are alternative
            -- dispatch layouts (for example three- and four-frame mixers), so
            -- their observed executions contribute to total timing coverage.
            stage_sample_count = stage_sample_count + pipeline_sample_count
            pipeline_reports[#pipeline_reports + 1] = {
                index = pipeline_index,
                signature = signature,
                measured_passes = measured_passes,
                sample_count = pipeline_sample_count,
                render_ns = pipeline_summary,
            }
        end
    end
    return {
        sample_count = stage_sample_count,
        render_ns = stage_summary,
        pipelines = pipeline_reports,
    }, pass_reports
end

local function write_report()
    if written then
        return
    end
    if timing_history_baselined then
        update_timing_histories(true)
    end
    update_measured_counters()
    written = true
    capture_metadata()

    local fresh_stage, fresh_passes = build_stage_report("fresh")
    local redraw_stage, redraw_passes = build_stage_report("redraw")
    local fresh_summary = fresh_stage.render_ns
    local redraw_summary = redraw_stage.render_ns
    -- A source-refresh presentation may execute both stages. Keep the summed
    -- quantiles as a conservative diagnostic, while the acceptance gate below
    -- checks each stage against the cadence at which it actually runs.
    local effective_summary = combined_summary(fresh_summary, redraw_summary)

    local fps = metadata.source_fps or 0
    local display_fps = metadata.display_fps or 0
    local display_resample = metadata.video_sync == "display-resample"
    -- A source-refresh presentation may execute both stages, but the stages
    -- do not run at the same cadence when the display refresh is a multiple
    -- of the source rate. Fresh frames follow the source cadence; redraws
    -- (including interpolation) must fit one presentation interval. Using
    -- the display interval for the sum falsely rejects smooth 60-fps video
    -- on 120/240-Hz displays even when both queues meet their real deadlines.
    local fresh_fps = fps > 0 and fps or display_fps
    local redraw_fps = display_fps > 0 and display_fps or fresh_fps
    local fresh_interval = fresh_fps > 0 and 1000000000 / fresh_fps or 0
    local redraw_interval = redraw_fps > 0 and 1000000000 / redraw_fps or 0
    local fresh_p95 = fresh_summary and fresh_summary.p95 or nil
    local redraw_p95 = redraw_summary and redraw_summary.p95 or nil
    local fresh_ratio = fresh_interval > 0 and fresh_p95 and
                        fresh_p95 / fresh_interval or nil
    local redraw_ratio = redraw_interval > 0 and redraw_p95 and
                         redraw_p95 / redraw_interval or nil
    local p95 = effective_summary and effective_summary.p95 or nil
    local p95_ratio
    if display_resample then
        p95_ratio = math.max(fresh_ratio or 0, redraw_ratio or 0)
    else
        p95_ratio = fresh_interval > 0 and p95 and p95 / fresh_interval or nil
    end
    -- Keep the legacy field name for consumers; stage-specific intervals and
    -- ratios below expose the two actual deadlines used by acceptance.
    local interval = fresh_interval
    local baseline = counter_baseline or {
        decoder = 0, output = 0, delayed = 0, mistimed = 0,
    }
    local counters = counter_totals or {
        decoder = 0, output = 0, delayed = 0, mistimed = 0,
    }
    local decoder_drops = counters.decoder
    local output_drops = counters.output
    local delayed_frames = counters.delayed
    local mistimed_frames = counters.mistimed
    local passes = {}
    for _, report in ipairs(fresh_passes) do
        passes[#passes + 1] = report
    end
    for _, report in ipairs(redraw_passes) do
        passes[#passes + 1] = report
    end
    table.sort(passes, function(a, b)
        if a.stage == b.stage then
            if a.pipeline == b.pipeline then
                return a.index < b.index
            end
            return a.pipeline < b.pipeline
        end
        return a.stage < b.stage
    end)

    local native_zero_copy = metadata.hwdec == "d3d12va" and
                             metadata.pixel_format == "d3d12" and
                             (metadata.hardware_pixel_format == "nv12" or
                              metadata.hardware_pixel_format == "p010" or
                              metadata.hardware_pixel_format == "p012")
    local zero_drops = decoder_drops == 0 and output_drops == 0
    local p95_in_budget = p95_ratio and p95_ratio < 0.8 or false
    local redraw_timing_available = not display_resample or
                                    redraw_stage.sample_count >= 30
    local smooth_display = not display_resample or
        (metadata.display_sync_active and delayed_frames == 0 and
         mistimed_frames == 0 and redraw_timing_available)
    local complete_timing_history = timing_history_gaps == 0
    local stats_overlay_visible = stats_overlay_seen and
                                  stats_overlay_samples > 0 and
                                  stats_overlay_missing_polls == 0
    local audio_playback_active = not metadata.audio_track_present or
                                  metadata.audio_active
    local total_sample_count = fresh_stage.sample_count +
                               redraw_stage.sample_count
    local report = {
        schema = 1,
        path = metadata.path,
        vo = metadata.vo,
        hwdec = metadata.hwdec,
        video_format = metadata.video_format,
        pixel_format = metadata.pixel_format,
        hardware_pixel_format = metadata.hardware_pixel_format,
        video_params = metadata.video_params,
        audio_track_present = metadata.audio_track_present,
        audio_active = metadata.audio_active,
        audio_output = metadata.audio_output,
        audio_params = metadata.audio_params,
        gpu_api = metadata.gpu_api,
        gpu_context = metadata.gpu_context,
        renderer_options = {
            scale = metadata.scale,
            cscale = metadata.cscale,
            dscale = metadata.dscale,
            scale_antiring = metadata.scale_antiring,
            cscale_antiring = metadata.cscale_antiring,
            dscale_antiring = metadata.dscale_antiring,
            video_sync = metadata.video_sync,
            interpolation = metadata.interpolation,
            tscale = metadata.tscale,
            tone_mapping = metadata.tone_mapping,
            peak_detect = metadata.peak_detect,
        },
        warmup_seconds = opts.warmup,
        timing_model = "sum_pass_quantiles_fresh_plus_redraw",
        sample_count = total_sample_count,
        fresh_sample_count = fresh_stage.sample_count,
        redraw_sample_count = redraw_stage.sample_count,
        timing_history_gaps = timing_history_gaps,
        counter_properties_valid = counter_properties_valid,
        invalid_counter_properties = invalid_counter_properties,
        stats_overlay_visible = stats_overlay_visible,
        stats_overlay_samples = stats_overlay_samples,
        stats_overlay_missing_polls = stats_overlay_missing_polls,
        render_ns = effective_summary,
        stages = {
            fresh = fresh_stage,
            redraw = redraw_stage,
        },
        source_fps = fps,
        display_fps = display_fps,
        frame_budget_fps = fresh_fps,
        frame_interval_ns = interval,
        p95_frame_interval_ratio = p95_ratio,
        fresh_frame_interval_ns = fresh_interval,
        redraw_frame_interval_ns = redraw_interval,
        p95_fresh_frame_interval_ratio = fresh_ratio,
        p95_redraw_frame_interval_ratio = redraw_ratio,
        decoder_dropped_frames = decoder_drops,
        output_dropped_frames = output_drops,
        display_sync_active = metadata.display_sync_active,
        vsync_ratio = metadata.vsync_ratio,
        vo_delayed_frames = delayed_frames,
        mistimed_frames = mistimed_frames,
        warmup_counter_baseline = baseline,
        passes = passes,
        acceptance = {
            native_d3d12va_zero_copy = native_zero_copy,
            zero_dropped_frames = zero_drops,
            zero_delayed_frames = delayed_frames == 0,
            zero_mistimed_frames = mistimed_frames == 0,
            display_sync_active = metadata.display_sync_active,
            interpolated_redraw_timing = redraw_timing_available,
            complete_timing_history = complete_timing_history,
            valid_frame_counters = counter_properties_valid,
            stats_overlay_visible = stats_overlay_visible,
            audio_playback_active = audio_playback_active,
            display_resample_passed = smooth_display,
            p95_under_80_percent = p95_in_budget,
            passed = native_zero_copy and zero_drops and p95_in_budget and
                     smooth_display and complete_timing_history and
                     counter_properties_valid and stats_overlay_visible and
                     audio_playback_active,
        },
        error = total_sample_count == 0 and
                "no GPU timing samples were reported" or nil,
    }

    local file, err = io.open(opts.output, "wb")
    if not file then
        mp.msg.error("Cannot write D3D12 benchmark report: " .. tostring(err))
        return
    end
    file:write(utils.format_json(report), "\n")
    file:close()
    if p95 then
        mp.msg.info(string.format(
            "Wrote %d fresh and %d redraw D3D12 timing samples to %s " ..
            "(conservative p95 %.3f ms)",
            fresh_stage.sample_count, redraw_stage.sample_count, opts.output,
            p95 / 1000000))
    else
        mp.msg.error(
            "Wrote D3D12 benchmark report without GPU timing samples to " ..
            opts.output)
    end
end

mp.register_event("file-loaded", function()
    first_frame_time = nil
    written = false
    metadata = {}
    timing_pipelines = {fresh = {}, redraw = {}}
    timing_history_baselined = false
    timing_history_gaps = 0
    timing_poll_index = 0
    last_metadata_time = nil
    counter_baseline = nil
    counter_last = nil
    counter_totals = nil
    counter_properties_valid = true
    invalid_counter_properties = {}
    stats_overlay_seen = false
    stats_overlay_samples = 0
    stats_overlay_missing_polls = 0
end)
-- Poll often enough that even mpv's supported 400 Hz display ceiling advances
-- only about 20 entries per read. Each read consumes new entries from the
-- GPU's 256-sample rolling histories, so coalesced property notifications do
-- not hide interpolation work.
mp.add_periodic_timer(1 / 20, record_timing_sample)
mp.add_periodic_timer(0.1, function()
    if opts.duration > 0 and first_frame_time and not written and
       mp.get_time() - first_frame_time >= opts.warmup + opts.duration then
        write_report()
        mp.commandv("quit", "0")
    end
end)
mp.register_event("end-file", write_report)
mp.register_event("shutdown", write_report)
