using System.Globalization;
using System.Text.Json;

namespace KytyPS5;

internal sealed record MeasuredTraceSummary(
    string SourcePath,
    string SourceFormat, // "telemetry_csv" | "frametimes_csv"
    int SampleCount,
    double DurationSeconds,
    double? RenderedFpsMedian,
    double? RenderedFpsMean,
    double? DisplayedFpsMedian,
    double? FgActivePct,
    double? P50Ms,
    double? P95Ms,
    double? P99Ms,
    double? WorstMs,
    double? PeakVramMiB,
    double? PeakGttMiB,
    double? PeakRamUsedMiB,
    double? MeanMemStallPct,
    double? PeakMemStallPct,
    double? MeanGpuWaitMsPerS,
    double? MeanVaWaitMsPerS,
    double? MeanArchiveIoMsPerS,
    double? MeanHlxGpuMs,
    double? MeanFgGpuMs);

internal sealed record AutoTuneChange(
    string Key,
    string Label,
    string CurrentValue,
    string ProposedValue,
    string Category, // "memory" | "pacing" | "upscaling" | "preset"
    string Evidence,
    bool Optional = false);

internal sealed record AutoTuneRecommendation(
    string TitleId,
    string GameName,
    bool HasEnoughEvidence,
    string Confidence, // "insufficient_samples" | "measured_trace" | "measured_frametimes"
    string Summary,
    MeasuredTraceSummary? Trace,
    List<AutoTuneChange> ProposedChanges,
    List<string> SystemAdvisories);

internal sealed record Bc250Preset(
    string Id,
    string Name,
    string Description,
    List<AutoTuneChange> Changes,
    List<string> Notes);

/// <summary>
/// BC-250-only game-specific AutoTune engine.
/// Strictly evidence-based, conservative, and reversible:
/// - Never invents metrics or recommends changes without measured trace data (>= 10 samples).
/// - Never modifies hardware clocks, governor ranges, voltage, firmware, sysctls, cheats, or saves.
/// - Respects verified per-title BC-250 memory policies (e.g. GTA VI zswap shrinker stays disabled/auto).
/// - Snapshots the per-game profile before applying any change so one-click rollback always works.
/// </summary>
internal static class AutoTune
{
    public const int MinimumSamples = 10;

    // Conservative BC-250 16 GiB unified memory thresholds (aligned with verified 13.85 GiB GTT guard)
    public const double HighGttMiB = 12_800.0;
    public const double CriticalGttMiB = 13_300.0;
    public const double HighMemStallPct = 5.0;
    public const double HighVaWaitMsPerS = 25.0;
    public const double HeavyHlxGpuMs = 3.5;

    private static readonly string[] PresetTiers =
        ["dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"];

    public static MeasuredTraceSummary? ParseTrace(string path)
    {
        if (string.IsNullOrWhiteSpace(path) || !File.Exists(path)) return null;
        string[] lines;
        try
        {
            lines = File.ReadAllLines(path);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return null;
        }
        if (lines.Length < 2) return null;

        var header = lines[0].Trim();
        if (header.StartsWith("t_s,", StringComparison.OrdinalIgnoreCase) &&
            header.Contains("rendered_fps", StringComparison.OrdinalIgnoreCase))
        {
            return ParseTelemetryCsv(path, lines);
        }
        return ParseFrameTimesCsv(path, lines);
    }

    private static MeasuredTraceSummary? ParseTelemetryCsv(string path, string[] lines)
    {
        var cols = lines[0].Split(',').Select(c => c.Trim().ToLowerInvariant()).ToArray();
        int Col(string name) => Array.IndexOf(cols, name);

        var iT = Col("t_s");
        var iRfps = Col("rendered_fps");
        var iDfps = Col("displayed_fps");
        var iFg = Col("fg_pct");
        var iP50 = Col("p50_ms");
        var iP95 = Col("p95_ms");
        var iP99 = Col("p99_ms");
        var iWorst = Col("worst_ms");
        var iVram = Col("vram_mib");
        var iGtt = Col("gtt_mib");
        var iRam = Col("ram_used_mib");
        var iStall = Col("mem_stall_pct");
        var iGpuW = Col("gpu_wait_ms_s");
        var iVaW = Col("va_wait_ms_s");
        var iArcW = Col("archive_io_ms_s");
        var iHlx = Col("hlx_gpu_ms");
        var iFgMs = Col("fg_gpu_ms");

        List<double> ts = [], rfps = [], dfps = [], fgPct = [], p50 = [], p95 = [], p99 = [], worst = [];
        List<double> vram = [], gtt = [], ram = [], stall = [], gpuW = [], vaW = [], arcW = [], hlx = [], fgMs = [];

        static bool TryCol(string[] parts, int idx, out double val)
        {
            val = 0;
            if (idx < 0 || idx >= parts.Length) return false;
            var s = parts[idx].Trim();
            return s.Length > 0 && double.TryParse(s, NumberStyles.Float, CultureInfo.InvariantCulture, out val)
                && !double.IsNaN(val) && !double.IsInfinity(val);
        }

        var samples = 0;
        for (var i = 1; i < lines.Length; i++)
        {
            var raw = lines[i].Trim();
            if (raw.Length == 0 || raw.StartsWith('#')) continue;
            var parts = raw.Split(',');
            if (!TryCol(parts, iRfps, out var rv)) continue;
            // Skip zero-frame startup/loading rows when counting rendered FPS statistics,
            // while still retaining peak memory readings!
            samples++;
            if (TryCol(parts, iT, out var tv)) ts.Add(tv);
            if (rv > 0.1) rfps.Add(rv);
            if (TryCol(parts, iDfps, out var dv) && dv > 0.1) dfps.Add(dv);
            if (TryCol(parts, iFg, out var fgv)) fgPct.Add(fgv);
            if (TryCol(parts, iP50, out var p50v) && p50v > 0.0) p50.Add(p50v);
            if (TryCol(parts, iP95, out var p95v) && p95v > 0.0) p95.Add(p95v);
            if (TryCol(parts, iP99, out var p99v) && p99v > 0.0) p99.Add(p99v);
            if (TryCol(parts, iWorst, out var wv) && wv > 0.0) worst.Add(wv);
            if (TryCol(parts, iVram, out var vv)) vram.Add(vv);
            if (TryCol(parts, iGtt, out var gv)) gtt.Add(gv);
            if (TryCol(parts, iRam, out var ramv)) ram.Add(ramv);
            if (TryCol(parts, iStall, out var sv)) stall.Add(sv);
            if (TryCol(parts, iGpuW, out var gwv)) gpuW.Add(gwv);
            if (TryCol(parts, iVaW, out var vwv)) vaW.Add(vwv);
            if (TryCol(parts, iArcW, out var awv)) arcW.Add(awv);
            if (TryCol(parts, iHlx, out var hv) && hv > 0.0) hlx.Add(hv);
            if (TryCol(parts, iFgMs, out var fmv) && fmv > 0.0) fgMs.Add(fmv);
        }

        if (samples == 0) return null;
        var duration = ts.Count >= 2 ? Math.Max(0.0, ts[^1] - ts[0]) : samples;
        return new MeasuredTraceSummary(
            SourcePath: path,
            SourceFormat: "telemetry_csv",
            SampleCount: rfps.Count > 0 ? rfps.Count : samples,
            DurationSeconds: Math.Round(duration, 2),
            RenderedFpsMedian: Median(rfps),
            RenderedFpsMean: Mean(rfps),
            DisplayedFpsMedian: Median(dfps),
            FgActivePct: Mean(fgPct),
            P50Ms: Median(p50),
            P95Ms: Median(p95),
            P99Ms: Median(p99),
            WorstMs: Max(worst),
            PeakVramMiB: Max(vram),
            PeakGttMiB: Max(gtt),
            PeakRamUsedMiB: Max(ram),
            MeanMemStallPct: Mean(stall),
            PeakMemStallPct: Max(stall),
            MeanGpuWaitMsPerS: Mean(gpuW),
            MeanVaWaitMsPerS: Mean(vaW),
            MeanArchiveIoMsPerS: Mean(arcW),
            MeanHlxGpuMs: Mean(hlx),
            MeanFgGpuMs: Mean(fgMs));
    }

    private static MeasuredTraceSummary? ParseFrameTimesCsv(string path, string[] lines)
    {
        var dts = new List<double>();
        var startRow = 0;
        if (lines.Length > 0 && !double.TryParse(lines[0].Split(',')[0].Trim(), NumberStyles.Float, CultureInfo.InvariantCulture, out _))
            startRow = 1;

        for (var i = startRow; i < lines.Length; i++)
        {
            var raw = lines[i].Trim();
            if (raw.Length == 0 || raw.StartsWith('#')) continue;
            var parts = raw.Split(',');
            var candidate = parts.Length >= 2 ? parts[1].Trim() : parts[0].Trim();
            if (double.TryParse(candidate, NumberStyles.Float, CultureInfo.InvariantCulture, out var ms) &&
                ms > 0.2 && ms < 5000.0)
            {
                dts.Add(ms);
            }
        }
        if (dts.Count == 0) return null;

        // Drop up to 60 warmup frames only if we have plenty of post-warmup frames
        var active = dts.Count > 180 ? dts.Skip(60).ToList() : dts;
        var sorted = active.OrderBy(x => x).ToList();
        var meanMs = active.Average();
        var p50 = Percentile(sorted, 0.50);
        var p95 = Percentile(sorted, 0.95);
        var p99 = Percentile(sorted, 0.99);
        var worst = sorted[^1];
        var durationS = active.Sum() / 1000.0;

        return new MeasuredTraceSummary(
            SourcePath: path,
            SourceFormat: "frametimes_csv",
            SampleCount: active.Count,
            DurationSeconds: Math.Round(durationS, 2),
            RenderedFpsMedian: p50 > 0 ? Math.Round(1000.0 / p50, 2) : null,
            RenderedFpsMean: meanMs > 0 ? Math.Round(1000.0 / meanMs, 2) : null,
            DisplayedFpsMedian: null,
            FgActivePct: null,
            P50Ms: Math.Round(p50, 2),
            P95Ms: Math.Round(p95, 2),
            P99Ms: Math.Round(p99, 2),
            WorstMs: Math.Round(worst, 2),
            PeakVramMiB: null,
            PeakGttMiB: null,
            PeakRamUsedMiB: null,
            MeanMemStallPct: null,
            PeakMemStallPct: null,
            MeanGpuWaitMsPerS: null,
            MeanVaWaitMsPerS: null,
            MeanArchiveIoMsPerS: null,
            MeanHlxGpuMs: null,
            MeanFgGpuMs: null);
    }

    public static AutoTuneRecommendation Analyze(
        Game game,
        IReadOnlyDictionary<string, string> currentValues,
        MeasuredTraceSummary? trace,
        HardwareSnapshot? hw = null)
    {
        var advisories = CollectDoctorAdvisories(hw);

        if (trace is null || trace.SampleCount < MinimumSamples)
        {
            var have = trace?.SampleCount ?? 0;
            return new AutoTuneRecommendation(
                game.TitleId,
                game.Name,
                HasEnoughEvidence: false,
                Confidence: "insufficient_samples",
                Summary: have == 0
                    ? "No measured trace found for this game. Run a short session with opt-in telemetry capture first — AutoTune never invents settings without real measurements."
                    : $"Trace only has {have} sample(s) (minimum {MinimumSamples} required). Capture a slightly longer gameplay run so recommendations are grounded in stable data.",
                Trace: trace,
                ProposedChanges: [],
                SystemAdvisories: advisories);
        }

        string Get(string key, string fallback = "") =>
            currentValues.TryGetValue(key, out var v) && !string.IsNullOrEmpty(v)
                ? v
                : KytyBridge.Options.FirstOrDefault(o => o.Id == key)?.Default ?? fallback;

        var changes = new List<AutoTuneChange>();
        void Propose(string key, string proposed, string category, string evidence, bool optional = false)
        {
            var cur = Get(key);
            if (string.Equals(cur, proposed, StringComparison.OrdinalIgnoreCase)) return;
            if (changes.Any(c => c.Key == key)) return;
            var label = KytyBridge.Options.FirstOrDefault(o => o.Id == key)?.Label ?? key;
            changes.Add(new AutoTuneChange(key, label, cur, proposed, category, evidence, optional));
        }

        var supportsUpscaler = SupportsUpscaler(game);
        var isGtaVi = string.Equals(game.TitleId, "PPSA38500", StringComparison.OrdinalIgnoreCase);
        // ASTRO BOT fixed render templates always upscale to 4K (selector-relocated.sh clears KYTY_UPSCALE_OUTPUT
        // because a smaller output mismatches the render template and rejects HLX frames).
        var isAstroBot = string.Equals(game.TitleId, "PPSA21567", StringComparison.OrdinalIgnoreCase);

        var peakGtt = trace.PeakGttMiB;
        var peakStall = trace.PeakMemStallPct;
        var lowHostRam = hw is { Memory.RamAvailableBytes: > 0 } && hw.Memory.RamAvailableBytes < 1_536L * 1024 * 1024;
        var highMemPressure = (peakGtt is >= HighGttMiB) || (peakStall is >= HighMemStallPct) || lowHostRam;
        var criticalMemPressure = peakGtt is >= CriticalGttMiB;

        // 0. Always enforce verified GTA VI (PPSA38500) zswap shrinker safeguard regardless of GTT peak
        var curShrinker = ZswapShrinker.Normalize(Get(ZswapShrinker.OptionId, "auto"));
        if (isGtaVi && curShrinker == "enabled")
        {
            Propose(ZswapShrinker.OptionId, "auto", "memory",
                "GTA VI (PPSA38500) policy keeps zswap shrinker disabled (Auto → N) to avoid asset streaming stalls.");
        }

        // 1. Conservative BC-250 16 GiB unified memory recommendations
        if (highMemPressure)
        {
            var memReason = peakGtt is >= HighGttMiB
                ? FormattableString.Invariant($"Measured peak GTT {peakGtt.Value / 1024.0:0.00} GiB ≥ {HighGttMiB / 1024.0:0.00} GiB BC-250 pressure threshold")
                : peakStall is >= HighMemStallPct
                    ? FormattableString.Invariant($"Measured memory PSI stall peaked at {peakStall.Value:0.0}% (≥ {HighMemStallPct:0.0}%)")
                    : FormattableString.Invariant($"Live host RAM available is {hw!.Memory.RamAvailableBytes / (1024.0 * 1024.0):0} MiB (< 1536 MiB)");

            // Zswap shrinker: strictly title-aware (GTA VI handled above and never enabled here).
            if (!isGtaVi && curShrinker == "disabled")
            {
                var zRes = ZswapShrinker.Resolve("auto", game.TitleId);
                var target = zRes.Desired == "Y" ? "auto" : "enabled";
                Propose(ZswapShrinker.OptionId, target, "memory",
                    $"{memReason}; restoring per-game zswap shrinker helps reclaim inactive pages before OOM.");
            }
            else if (!isGtaVi && curShrinker == "auto" && criticalMemPressure && ZswapShrinker.Resolve("auto", game.TitleId).Desired == "unchanged")
            {
                Propose(ZswapShrinker.OptionId, "enabled", "memory",
                    $"{memReason}; enabling per-game zswap shrinker provides extra headroom on 16 GiB BC-250 (restored automatically on exit).",
                    optional: true);
            }

            // AMM GTT reclamation safeguards
            if (Get("KYTY_AMM_DEMOTE", "1") == "0")
            {
                Propose("KYTY_AMM_DEMOTE", "1", "memory",
                    $"{memReason}; re-enabling AMM unused GTT block demotion reduces unified memory footprint.");
            }
            if (Get("KYTY_AMM_RESIDENT_PACK", "1") == "0")
            {
                Propose("KYTY_AMM_RESIDENT_PACK", "1", "memory",
                    $"{memReason}; re-enabling AMM resident packing reduces GTT fragmentation.");
            }

            // Frame Generation consumes ~250-350 MiB of GTT for optical flow & interpolation surfaces
            if (criticalMemPressure && supportsUpscaler && !string.Equals(Get("framegen", "auto"), "off", StringComparison.OrdinalIgnoreCase))
            {
                Propose("framegen", "off", "memory",
                    FormattableString.Invariant($"Measured peak GTT {peakGtt!.Value / 1024.0:0.00} GiB is near the 13.85 GiB BC-250 ceiling; disabling native FrameGen reclaims ~250–350 MiB."));
            }

            // 4K upscaler output uses extra swapchain/history buffers on 16 GiB BC-250 (skip for ASTRO BOT fixed-4K templates)
            if (supportsUpscaler && !isAstroBot && Get("upscale_output", "display") == "3840x2160")
            {
                Propose("upscale_output", "2560x1440", "memory",
                    $"{memReason}; targeting 1440p upscaler output reduces history & swapchain buffer footprint.");
            }

            // Step down extreme quality preset by one conservative tier under memory pressure
            if (supportsUpscaler)
            {
                var curPreset = Get("upscale_preset", "dynamic");
                if (curPreset is "dlaa" or "ultra_quality")
                {
                    Propose("upscale_preset", StepDownPreset(curPreset), "memory",
                        $"{memReason}; stepping internal render preset down one tier reduces GTT render-target usage.");
                }
            }
        }

        // 2. VA sync batching evidence
        if (trace.MeanVaWaitMsPerS is >= HighVaWaitMsPerS && Get("KYTY_AMM_VA_BATCH", "1") == "0")
        {
            Propose("KYTY_AMM_VA_BATCH", "1", "pacing",
                FormattableString.Invariant($"Measured VA wait averaged {trace.MeanVaWaitMsPerS.Value:0.0} ms/s (≥ {HighVaWaitMsPerS:0.0} ms/s); enabling deferred VA batching reduces page-table stalls."));
        }

        // 3. Conservative frametime & upscaler tuning (never steps below "performance";
        //    threshold 27.5 FPS / 40 ms p95 avoids false triggers on locked 29.94 FPS PS5 titles!)
        var renderedFps = trace.RenderedFpsMedian ?? trace.RenderedFpsMean;
        var p95 = trace.P95Ms;
        var gpuStruggling = (renderedFps is > 1.0 and < 27.5) || (p95 is > 40.0);
        if (gpuStruggling && supportsUpscaler)
        {
            var fpsEvidence = renderedFps is not null && p95 is not null
                ? FormattableString.Invariant($"Measured median {renderedFps.Value:0.0} rendered FPS, p95 {p95.Value:0.0} ms")
                : renderedFps is not null
                    ? FormattableString.Invariant($"Measured median {renderedFps.Value:0.0} rendered FPS (< 27.5 FPS)")
                    : FormattableString.Invariant($"Measured p95 frametime {p95!.Value:0.0} ms (> 40 ms)");

            var curPreset = Get("upscale_preset", "dynamic");
            if (curPreset is "dlaa" or "ultra_quality" or "quality" or "balanced")
            {
                Propose("upscale_preset", StepDownPreset(curPreset), "upscaling",
                    $"{fpsEvidence}; stepping render preset down one tier lowers GPU load conservatively.");
            }
        }
        else if (!highMemPressure &&
                 supportsUpscaler &&
                 renderedFps is >= 29.0 and <= 48.0 &&
                 (peakGtt is null or < 12_000.0) &&
                 string.Equals(Get("framegen", "auto"), "off", StringComparison.OrdinalIgnoreCase))
        {
            Propose("framegen", "auto", "upscaling",
                FormattableString.Invariant($"Measured {renderedFps.Value:0.0} rendered FPS with safe BC-250 memory headroom; native FSR 3.1 FrameGen (Auto) can smooth motion cadence."),
                optional: true);
        }

        // Heavy 4K HelixSR pass (> 3.5 ms) can always step down to 1440p output conservatively
        // (skip for ASTRO BOT, whose fixed render templates require 4K output).
        if (supportsUpscaler && !isAstroBot && trace.MeanHlxGpuMs is >= HeavyHlxGpuMs && Get("upscale_output", "display") == "3840x2160")
        {
            Propose("upscale_output", "2560x1440", "upscaling",
                FormattableString.Invariant($"Measured HelixSR GPU pass averaged {trace.MeanHlxGpuMs.Value:0.00} ms at 4K; 1440p output trims upscaler cost."));
        }

        var confidence = trace.SourceFormat == "telemetry_csv" ? "measured_trace" : "measured_frametimes";
        var summary = changes.Count == 0
            ? FormattableString.Invariant($"Analyzed {trace.SampleCount} samples ({trace.DurationSeconds:0.0}s). Current BC-250 settings already look well-balanced — no changes recommended.")
            : FormattableString.Invariant($"Analyzed {trace.SampleCount} samples ({trace.DurationSeconds:0.0}s). Found {changes.Count} conservative, reversible recommendation(s) backed by measured data.");

        return new AutoTuneRecommendation(
            game.TitleId,
            game.Name,
            HasEnoughEvidence: true,
            Confidence: confidence,
            Summary: summary,
            Trace: trace,
            ProposedChanges: changes,
            SystemAdvisories: advisories);
    }

    public static Bc250Preset BuildPreset(
        string presetId,
        Game game,
        IReadOnlyDictionary<string, string> currentValues,
        HardwareSnapshot? hw = null)
    {
        string Get(string key, string fallback = "") =>
            currentValues.TryGetValue(key, out var v) && !string.IsNullOrEmpty(v)
                ? v
                : KytyBridge.Options.FirstOrDefault(o => o.Id == key)?.Default ?? fallback;

        var supportsUpscaler = SupportsUpscaler(game);
        var isAstroBot = string.Equals(game.TitleId, "PPSA21567", StringComparison.OrdinalIgnoreCase);
        var lowRam = hw is { Memory.RamAvailableBytes: > 0 } && hw.Memory.RamAvailableBytes < 2_048L * 1024 * 1024;
        var changes = new List<AutoTuneChange>();
        var notes = new List<string>();

        void Add(string key, string val, string reason)
        {
            var cur = Get(key);
            if (string.Equals(cur, val, StringComparison.OrdinalIgnoreCase)) return;
            var label = KytyBridge.Options.FirstOrDefault(o => o.Id == key)?.Label ?? key;
            changes.Add(new AutoTuneChange(key, label, cur, val, "preset", reason));
        }

        switch (presetId.Trim().ToLowerInvariant())
        {
            case "fidelity":
                if (supportsUpscaler)
                {
                    Add("upscale_preset", "quality", "Higher internal render resolution for sharpest image.");
                    Add("upscale_output", "display", "Matches connected display output resolution.");
                    Add("framegen", "off", "Pure rendered cadence without interpolated frames.");
                }
                Add("zswap_shrinker", "auto", "Respects verified per-title BC-250 zswap shrinker policy.");
                Add("KYTY_AMM_VA_BATCH", "1", "Keeps deferred VA sync batching active.");
                Add("KYTY_AMM_DEMOTE", "1", "Keeps AMM unused GTT demotion active.");
                notes.Add("Prioritizes native/quality sharpness and lowest input latency without Frame Generation.");
                return new Bc250Preset("fidelity", "Fidelity (Native / Quality)",
                    "Sharpest image quality with FrameGen off and verified BC-250 memory safeguards.", changes, notes);

            case "performance":
                if (supportsUpscaler)
                {
                    Add("upscale_preset", "performance", "Lower internal render resolution for higher GPU headroom.");
                    if (!isAstroBot)
                        Add("upscale_output", "2560x1440", "Caps upscaler output buffers at 1440p to protect 16 GiB GTT.");
                    Add("framegen", lowRam ? "off" : "fsr3",
                        lowRam
                            ? "Host RAM headroom < 2 GiB; keeps FrameGen off to avoid OOM pressure."
                            : "Enables native FSR 3.1 Frame Generation when supported by the title.");
                }
                Add("zswap_shrinker", "auto", "Respects per-title BC-250 shrinker policy (Yōtei=Y, GTA VI=N).");
                Add("KYTY_AMM_VA_BATCH", "1", "Deferred VA sync batching reduces page-table stalls.");
                Add("KYTY_AMM_DEMOTE", "1", "Reclaims unused GTT blocks under memory pressure.");
                Add("KYTY_AMM_RESIDENT_PACK", "1", "Packs resident allocations to reduce GTT fragmentation.");
                notes.Add("Maximizes GPU and memory headroom on the 16 GiB BC-250 APU.");
                return new Bc250Preset("performance", "Performance (Smooth / Low-VRAM)",
                    "Maximizes frame pacing and memory headroom on BC-250 while respecting per-title memory rules.", changes, notes);

            default: // "balanced"
                if (supportsUpscaler)
                {
                    Add("upscale_preset", "balanced", "Balanced internal render resolution for BC-250 1440p.");
                    if (!isAstroBot)
                        Add("upscale_output", "2560x1440", "1440p upscaler target balances clarity and 16 GiB GTT usage.");
                    Add("framegen", (lowRam || isAstroBot) ? "off" : "auto",
                        lowRam
                            ? "Host RAM headroom < 2 GiB; keeps FrameGen off conservatively."
                            : isAstroBot
                                ? "ASTRO BOT runs near 60 FPS natively at 1440p -> 4K; keeps FrameGen off."
                                : "Engages native FSR 3.1 FrameGen automatically below 50 FPS.");
                }
                Add("zswap_shrinker", "auto", "Uses verified per-title BC-250 zswap policy.");
                Add("KYTY_AMM_VA_BATCH", "1", "Keeps Superkeka deferred VA sync batching enabled.");
                Add("KYTY_AMM_DEMOTE", "1", "Keeps AMM unused GTT block demotion enabled.");
                notes.Add("Recommended everyday BC-250 balance of clarity, frame pacing, and 16 GiB memory safety.");
                return new Bc250Preset("balanced", "Balanced (BC-250 Recommended)",
                    "Balanced clarity, smoothness, and conservative 16 GiB BC-250 memory headroom.", changes, notes);
        }
    }

    public static (bool Ok, string Message, string? BackupPath) ApplyChanges(
        Game game,
        IEnumerable<AutoTuneChange> changes,
        bool includeOptional = false)
    {
        var toApply = changes.Where(c => includeOptional || !c.Optional).ToList();
        if (toApply.Count == 0)
            return (false, "No profile changes to apply.", null);

        // Always guarantee a pre-change backup exists, even if the game previously had pure defaults!
        var prof = KytyBridge.ProfileFile(game.TitleId, game.Path);
        if (!File.Exists(prof))
        {
            var baseline = KytyBridge.Load(game.TitleId, game.Path);
            KytyBridge.Save(game.TitleId, game.Path, baseline);
        }
        var backup = SnapshotUnique(game.TitleId, game.Path);

        KytyBridge.UpdateProfile(game.TitleId, game.Path, values =>
        {
            foreach (var c in toApply)
                values[c.Key] = c.ProposedValue;
        }, clearMenuPreferences: false);
        var clearKeys = new List<string>();
        if (toApply.Any(c => c.Key is "upscaler" or "upscale_preset" or "upscale_output"))
            clearKeys.Add("upscaler");
        if (toApply.Any(c => c.Key is "framegen" or "fg_mode"))
            clearKeys.Add("framegen");
        if (clearKeys.Count > 0)
            KytyBridge.ClearMenuOverrides(game.TitleId, game.Path, [.. clearKeys]);

        return (true,
            $"Applied {toApply.Count} reversible setting(s) for {game.Name}. Backup saved as {Path.GetFileName(backup ?? "profile.bak")}.",
            backup);
    }

    public static (bool Ok, string Message) RevertLast(Game game) =>
        CrashDiagnostics.RollbackLastProfile(game.TitleId, game.Path);

    private static string? SnapshotUnique(string titleId, string ebootPath)
    {
        var prof = KytyBridge.ProfileFile(titleId, ebootPath);
        if (!File.Exists(prof)) return null;
        Directory.CreateDirectory(CrashDiagnostics.ProfileBackupDir);
        var stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fff", CultureInfo.InvariantCulture);
        var baseName = Path.GetFileName(prof);
        var dest = Path.Combine(CrashDiagnostics.ProfileBackupDir, $"{baseName}.{stamp}.bak");
        File.Copy(prof, dest, overwrite: true);
        if (File.Exists(prof + ".graphics.json"))
            File.Copy(prof + ".graphics.json", dest + ".graphics.json", overwrite: true);
        return dest;
    }

    private static bool SupportsUpscaler(Game game)
    {
        var st = UpscalerProfiles.Get(game.Path);
        if (st is not null)
            return st.Profile is not null || string.Equals(st.State, "supported", StringComparison.OrdinalIgnoreCase);
        return true;
    }

    private static List<string> CollectDoctorAdvisories(HardwareSnapshot? hw)
    {
        var list = new List<string>();
        if (hw is null) return list;
        foreach (var f in hw.Capabilities.Findings)
        {
            if (f.Status == "warn" && f.Id is "bc250_mglru_min_ttl" or "bc250_compact_unevictable" or "zswap_shrinker" or "memlock")
            {
                list.Add($"[Doctor · read-only] {f.Title} ({f.Value}): {f.Recommendation}");
            }
        }
        return list;
    }

    private static string StepDownPreset(string current)
    {
        var idx = Array.IndexOf(PresetTiers, current);
        if (idx < 0) return "balanced";
        // Never automatically step below "performance" (index 4)
        return PresetTiers[Math.Min(idx + 1, 4)];
    }

    private static double? Median(List<double> values)
    {
        if (values.Count == 0) return null;
        var sorted = values.OrderBy(x => x).ToList();
        return Math.Round(Percentile(sorted, 0.50), 2);
    }

    private static double? Mean(List<double> values) =>
        values.Count == 0 ? null : Math.Round(values.Average(), 2);

    private static double? Max(List<double> values) =>
        values.Count == 0 ? null : Math.Round(values.Max(), 2);

    private static double Percentile(List<double> sorted, double p)
    {
        if (sorted.Count == 0) return 0;
        var idx = (int)Math.Ceiling(p * sorted.Count) - 1;
        return sorted[Math.Clamp(idx, 0, sorted.Count - 1)];
    }
}
