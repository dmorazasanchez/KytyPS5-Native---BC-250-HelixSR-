using System.Globalization;
using System.Text.Json;

namespace KytyPS5;

internal sealed record LabRunMetadata(
    string Label,
    string TitleId,
    string GameName,
    string GameVersion,
    string CapturedAt,
    string? TraceFile,
    string? ScreenshotFile,
    Dictionary<string, string> Settings);

internal sealed record LabRun(
    string Id,
    string Label,
    string TitleId,
    string CapturedAt,
    string DirectoryPath,
    string? TracePath,
    string? ScreenshotPath,
    MeasuredTraceSummary? Trace,
    Dictionary<string, string> Settings);

internal sealed record LabMetricDelta(
    string Name,
    string Unit,
    double? ValueA,
    double? ValueB,
    double? Delta, // B - A
    bool HigherIsBetter);

internal sealed record LabComparison(
    LabRun RunA,
    LabRun RunB,
    List<LabMetricDelta> Metrics,
    List<(string Key, string ValueA, string ValueB)> SettingsDiff);

/// <summary>
/// Graphics Lab: local-only screenshot and measured frametime/telemetry A/B comparison store.
/// Never auto-uploads data; never invents metrics when a trace omits a column.
/// </summary>
internal static class GraphicsLab
{
    private static readonly JsonSerializerOptions JsonOpts = new() { WriteIndented = true };
    private static readonly string[] ImageExtensions = [".png", ".jpg", ".jpeg", ".webp", ".bmp"];

    public static string RootDir => Path.Combine(CrashDiagnostics.StateRoot, "graphics-lab");

    public static string GameDir(string titleId)
    {
        var safe = SanitizeSegment(string.IsNullOrWhiteSpace(titleId) ? "global" : titleId);
        return Path.Combine(RootDir, safe);
    }

    public static (string RunDir, string TelemetryCsvPath, string FrameTimesCsvPath) PrepareCaptureSession(
        Game game,
        string? label = null)
    {
        var stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture);
        var slug = SanitizeSegment(string.IsNullOrWhiteSpace(label) ? "capture" : label);
        var dir = Path.Combine(GameDir(game.TitleId), $"{stamp}-{slug}");
        Directory.CreateDirectory(dir);

        var values = KytyBridge.Load(game.TitleId, game.Path);
        var relevantKeys = new[]
        {
            "resolution", "hdr", "nativeRt", "upscaler", "upscale_preset", "upscale_output",
            "framegen", "fg_mode", "zswap_shrinker", "KYTY_AMM_VA_BATCH", "KYTY_AMM_DEMOTE",
            "KYTY_AMM_RESIDENT_PACK", "KYTY_NATIVE_GPU_PM4_MODE", ImplementationSettings.Backend,
        };
        var captured = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (var k in relevantKeys)
        {
            if (values.TryGetValue(k, out var v)) captured[k] = v;
        }

        var meta = new LabRunMetadata(
            Label: string.IsNullOrWhiteSpace(label) ? $"Capture {stamp}" : label.Trim(),
            TitleId: game.TitleId,
            GameName: game.Name,
            GameVersion: game.Version,
            CapturedAt: DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
            TraceFile: "telemetry.csv",
            ScreenshotFile: null,
            Settings: captured);
        File.WriteAllText(Path.Combine(dir, "run-meta.json"), JsonSerializer.Serialize(meta, JsonOpts));

        return (dir, Path.Combine(dir, "telemetry.csv"), Path.Combine(dir, "frametimes.csv"));
    }

    public static LabRun? SaveImportedRun(
        string titleId,
        string gameName,
        string gameVersion,
        string label,
        string? traceSourcePath,
        string? screenshotSourcePath,
        IReadOnlyDictionary<string, string>? settings = null)
    {
        if (string.IsNullOrWhiteSpace(traceSourcePath) && string.IsNullOrWhiteSpace(screenshotSourcePath))
            return null;

        var stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fff", CultureInfo.InvariantCulture);
        var dir = Path.Combine(GameDir(titleId), $"{stamp}-{SanitizeSegment(label)}");
        Directory.CreateDirectory(dir);

        string? traceName = null;
        if (!string.IsNullOrWhiteSpace(traceSourcePath) && File.Exists(traceSourcePath))
        {
            traceName = Path.GetFileName(traceSourcePath);
            if (!traceName.EndsWith(".csv", StringComparison.OrdinalIgnoreCase)) traceName += ".csv";
            File.Copy(traceSourcePath, Path.Combine(dir, traceName), overwrite: true);
        }

        string? shotName = null;
        if (!string.IsNullOrWhiteSpace(screenshotSourcePath) && File.Exists(screenshotSourcePath))
        {
            var ext = Path.GetExtension(screenshotSourcePath).ToLowerInvariant();
            if (!ImageExtensions.Contains(ext)) ext = ".png";
            shotName = "screenshot" + ext;
            File.Copy(screenshotSourcePath, Path.Combine(dir, shotName), overwrite: true);
        }

        var dict = settings is not null
            ? new Dictionary<string, string>(settings, StringComparer.Ordinal)
            : new Dictionary<string, string>(StringComparer.Ordinal);
        var meta = new LabRunMetadata(
            Label: string.IsNullOrWhiteSpace(label) ? $"Run {stamp}" : label.Trim(),
            TitleId: titleId,
            GameName: gameName,
            GameVersion: gameVersion,
            CapturedAt: DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
            TraceFile: traceName,
            ScreenshotFile: shotName,
            Settings: dict);
        File.WriteAllText(Path.Combine(dir, "run-meta.json"), JsonSerializer.Serialize(meta, JsonOpts));
        return LoadRun(dir);
    }

    public static (bool Ok, string Message) AttachScreenshot(LabRun run, string imagePath)
    {
        if (!File.Exists(imagePath)) return (false, "Selected screenshot file does not exist.");
        var ext = Path.GetExtension(imagePath).ToLowerInvariant();
        if (!ImageExtensions.Contains(ext))
            return (false, "Unsupported image format. Choose a .png, .jpg, .webp, or .bmp screenshot.");
        try
        {
            var destName = "screenshot" + ext;
            var destPath = Path.Combine(run.DirectoryPath, destName);
            File.Copy(imagePath, destPath, overwrite: true);

            var metaPath = Path.Combine(run.DirectoryPath, "run-meta.json");
            LabRunMetadata? meta = null;
            if (File.Exists(metaPath))
            {
                try { meta = JsonSerializer.Deserialize<LabRunMetadata>(File.ReadAllText(metaPath)); }
                catch { }
            }
            var updated = (meta ?? new LabRunMetadata(
                run.Label, run.TitleId, run.TitleId, "", run.CapturedAt,
                run.TracePath is not null ? Path.GetFileName(run.TracePath) : null,
                destName, run.Settings)) with { ScreenshotFile = destName };
            File.WriteAllText(metaPath, JsonSerializer.Serialize(updated, JsonOpts));
            return (true, $"Attached {Path.GetFileName(imagePath)} to {run.Label}.");
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return (false, e.Message);
        }
    }

    public static List<LabRun> ListRuns(string titleId)
    {
        var results = new List<LabRun>();
        var dir = GameDir(titleId);
        if (Directory.Exists(dir))
        {
            foreach (var sub in Directory.EnumerateDirectories(dir).OrderByDescending(d => d, StringComparer.Ordinal))
            {
                var run = LoadRun(sub);
                if (run is not null) results.Add(run);
            }
        }
        return results;
    }

    public static LabRun? LoadRun(string runDir)
    {
        if (!Directory.Exists(runDir)) return null;
        LabRunMetadata? meta = null;
        var metaPath = Path.Combine(runDir, "run-meta.json");
        if (File.Exists(metaPath))
        {
            try { meta = JsonSerializer.Deserialize<LabRunMetadata>(File.ReadAllText(metaPath)); }
            catch { }
        }

        string? tracePath = null;
        if (!string.IsNullOrWhiteSpace(meta?.TraceFile))
        {
            var candidate = Path.Combine(runDir, meta.TraceFile);
            if (File.Exists(candidate)) tracePath = candidate;
        }
        tracePath ??= new[] { "telemetry.csv", "frametimes.csv" }
            .Select(n => Path.Combine(runDir, n))
            .FirstOrDefault(File.Exists)
            ?? Directory.EnumerateFiles(runDir, "*.csv").FirstOrDefault();

        string? shotPath = null;
        if (!string.IsNullOrWhiteSpace(meta?.ScreenshotFile))
        {
            var candidate = Path.Combine(runDir, meta.ScreenshotFile);
            if (File.Exists(candidate)) shotPath = candidate;
        }
        shotPath ??= Directory.EnumerateFiles(runDir)
            .FirstOrDefault(f => ImageExtensions.Contains(Path.GetExtension(f).ToLowerInvariant()));

        var trace = tracePath is not null ? AutoTune.ParseTrace(tracePath) : null;
        var id = Path.GetFileName(runDir);
        return new LabRun(
            Id: id,
            Label: meta?.Label ?? id,
            TitleId: meta?.TitleId ?? Path.GetFileName(Path.GetDirectoryName(runDir) ?? ""),
            CapturedAt: meta?.CapturedAt ?? Directory.GetCreationTimeUtc(runDir).ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
            DirectoryPath: runDir,
            TracePath: tracePath,
            ScreenshotPath: shotPath,
            Trace: trace,
            Settings: meta?.Settings ?? new Dictionary<string, string>(StringComparer.Ordinal));
    }

    public static string? FindLatestTraceForGame(string titleId)
    {
        var runs = ListRuns(titleId);
        var fromLab = runs.FirstOrDefault(r => r.Trace is not null)?.TracePath;
        if (fromLab is not null) return fromLab;

        var logsDir = Path.Combine(CrashDiagnostics.StateRoot, "logs");
        if (!Directory.Exists(logsDir)) return null;
        return Directory.EnumerateFiles(logsDir, "telemetry-*.csv")
            .OrderByDescending(File.GetLastWriteTimeUtc)
            .FirstOrDefault();
    }

    public static LabComparison Compare(LabRun runA, LabRun runB)
    {
        var a = runA.Trace;
        var b = runB.Trace;
        var metrics = new List<LabMetricDelta>();

        void AddMetric(string name, string unit, double? va, double? vb, bool higherBetter)
        {
            if (va is null && vb is null) return;
            double? delta = (va is not null && vb is not null) ? Math.Round(vb.Value - va.Value, 2) : null;
            metrics.Add(new LabMetricDelta(name, unit, va, vb, delta, higherBetter));
        }

        AddMetric("Rendered FPS (median)", "FPS", a?.RenderedFpsMedian, b?.RenderedFpsMedian, true);
        AddMetric("Displayed FPS (median)", "FPS", a?.DisplayedFpsMedian, b?.DisplayedFpsMedian, true);
        AddMetric("Frametime p50", "ms", a?.P50Ms, b?.P50Ms, false);
        AddMetric("Frametime p95", "ms", a?.P95Ms, b?.P95Ms, false);
        AddMetric("Frametime p99 (1% low)", "ms", a?.P99Ms, b?.P99Ms, false);
        AddMetric("Worst frametime spike", "ms", a?.WorstMs, b?.WorstMs, false);
        AddMetric("Peak GTT", "MiB", a?.PeakGttMiB, b?.PeakGttMiB, false);
        AddMetric("Peak VRAM", "MiB", a?.PeakVramMiB, b?.PeakVramMiB, false);
        AddMetric("Peak RAM used", "MiB", a?.PeakRamUsedMiB, b?.PeakRamUsedMiB, false);
        AddMetric("Memory PSI stall (peak)", "%", a?.PeakMemStallPct, b?.PeakMemStallPct, false);
        AddMetric("HelixSR GPU pass", "ms", a?.MeanHlxGpuMs, b?.MeanHlxGpuMs, false);
        AddMetric("FrameGen GPU pass", "ms", a?.MeanFgGpuMs, b?.MeanFgGpuMs, false);
        AddMetric("VA wait", "ms/s", a?.MeanVaWaitMsPerS, b?.MeanVaWaitMsPerS, false);

        var allKeys = runA.Settings.Keys.Union(runB.Settings.Keys, StringComparer.Ordinal).OrderBy(k => k, StringComparer.Ordinal);
        var diff = new List<(string Key, string ValueA, string ValueB)>();
        foreach (var key in allKeys)
        {
            var va = runA.Settings.GetValueOrDefault(key, "(default)");
            var vb = runB.Settings.GetValueOrDefault(key, "(default)");
            if (!string.Equals(va, vb, StringComparison.Ordinal))
                diff.Add((key, va, vb));
        }

        return new LabComparison(runA, runB, metrics, diff);
    }

    public static string FormatMetricDelta(LabMetricDelta m)
    {
        static string Fmt(double? v, string u) =>
            v is null ? "N/A" : string.Format(CultureInfo.InvariantCulture, "{0:0.##} {1}", v.Value, u);
        if (m.Delta is null)
            return $"{Fmt(m.ValueA, m.Unit)}  →  {Fmt(m.ValueB, m.Unit)}";
        var sign = m.Delta.Value > 0 ? "+" : "";
        return $"{Fmt(m.ValueA, m.Unit)}  →  {Fmt(m.ValueB, m.Unit)}  ({sign}{m.Delta.Value.ToString("0.##", CultureInfo.InvariantCulture)} {m.Unit})";
    }

    private static string SanitizeSegment(string s)
    {
        var chars = s.Trim().Select(c => char.IsLetterOrDigit(c) || c is '-' or '_' ? c : '-').ToArray();
        var clean = new string(chars).Trim('-');
        return clean.Length > 0 ? clean[..Math.Min(clean.Length, 40)] : "run";
    }
}
