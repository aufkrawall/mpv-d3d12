-- Collect reproducible D3D12 acceptance metrics without changing playback.
-- Usage is documented in DOCS/d3d12.md.

local mp = require "mp"
local utils = require "mp.utils"

local opts = {
    output = "d3d12-benchmark.json",
    warmup = 5,
}
require "mp.options".read_options(opts, "d3d12-benchmark")

local samples = {}
local first_frame_time
local last_frame
local written = false
local metadata = {}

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

local function capture_metadata()
    local fps = mp.get_property_number("container-fps", 0)
    if fps <= 0 then
        fps = mp.get_property_number("estimated-vf-fps", 0)
    end
    metadata = {
        path = mp.get_property("path"),
        vo = mp.get_property("current-vo"),
        hwdec = mp.get_property("hwdec-current"),
        video_format = mp.get_property("video-format"),
        video_params = mp.get_property_native("video-params"),
        gpu_api = option("gpu-api"),
        gpu_context = option("gpu-context"),
        source_fps = fps,
        decoder_dropped_frames =
            mp.get_property_number("decoder-frame-drop-count", 0),
        output_dropped_frames = mp.get_property_number("frame-drop-count", 0),
    }
end

local function total_last_render_time()
    local passes = mp.get_property_native("vo-passes")
    if not passes or not passes.fresh then
        return nil
    end
    local total = 0
    for _, pass in ipairs(passes.fresh) do
        total = total + (pass.last or 0)
    end
    return total > 0 and total or nil
end

local function record_frame()
    local frame = mp.get_property_number("estimated-frame-number")
    if not frame or frame == last_frame then
        return
    end
    last_frame = frame
    capture_metadata()
    local now = mp.get_time()
    first_frame_time = first_frame_time or now
    if now - first_frame_time < opts.warmup then
        return
    end
    local render_time = total_last_render_time()
    if render_time then
        samples[#samples + 1] = render_time
    end
end

local function write_report()
    if written then
        return
    end
    written = true
    table.sort(samples)
    local sum = 0
    for _, sample in ipairs(samples) do
        sum = sum + sample
    end

    local fps = metadata.source_fps or 0
    local interval = fps > 0 and 1000000000 / fps or 0
    local p95 = #samples > 0 and percentile(samples, 0.95) or nil
    local report = {
        schema = 1,
        path = metadata.path,
        vo = metadata.vo,
        hwdec = metadata.hwdec,
        video_format = metadata.video_format,
        video_params = metadata.video_params,
        gpu_api = metadata.gpu_api,
        gpu_context = metadata.gpu_context,
        warmup_seconds = opts.warmup,
        sample_count = #samples,
        render_ns = #samples > 0 and {
            average = sum / #samples,
            p50 = percentile(samples, 0.50),
            p95 = p95,
            p99 = percentile(samples, 0.99),
            maximum = samples[#samples],
        } or nil,
        source_fps = fps,
        frame_interval_ns = interval,
        p95_frame_interval_ratio =
            interval > 0 and p95 and p95 / interval or nil,
        decoder_dropped_frames = metadata.decoder_dropped_frames,
        output_dropped_frames = metadata.output_dropped_frames,
        error = #samples == 0 and "no GPU timing samples were reported" or nil,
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
            "Wrote %d D3D12 benchmark samples to %s (p95 %.3f ms)",
            #samples, opts.output, p95 / 1000000))
    else
        mp.msg.error("Wrote D3D12 benchmark report without GPU timing samples to "
                     .. opts.output)
    end
end

mp.register_event("file-loaded", function()
    samples = {}
    first_frame_time = nil
    last_frame = nil
    written = false
    metadata = {}
end)
-- estimated-frame-number is not guaranteed to emit property-change events for
-- every presented frame. Poll it at a higher rate and de-duplicate by number.
mp.add_periodic_timer(1 / 120, record_frame)
mp.register_event("end-file", write_report)
mp.register_event("shutdown", write_report)
