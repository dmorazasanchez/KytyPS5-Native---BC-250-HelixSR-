using System.Diagnostics;
using System.Text.Json;

namespace KytyPS5;

internal sealed record KytyLocalStatus(
    string Version,
    string Mode,
    string? AppImagePath,
    string? AppImageTarget,
    bool Writable,
    bool RollbackAvailable,
    string? RollbackVersion,
    string Repo);

internal sealed record HelixLocalStatus(
    string Repo,
    string? InstalledVersion,
    bool Fsr4Installed,
    long Fsr4Dx12Size,
    long Fsr4VkSize,
    bool DlssInstalled,
    long DlssSize,
    int DlssShaders,
    bool DlssVulkan,
    string? DlssVersion,
    bool DlssRollbackAvailable,
    bool BuildCachePresent);

internal sealed record ProtonCandidate(string Name, string Path, string Version, bool Compatible);

internal sealed record ProtonStatus(bool Registered, string? Path, string? Version, List<ProtonCandidate> Candidates);

internal sealed record LocalHelixRelease(string Tag, string Path, bool HasFsr4, bool HasDlss, bool DlssVulkan);

internal sealed record HelixToolsStatus(
    string? PythonNumpy,
    string? DxcWin,
    string? DxcVk,
    List<LocalHelixRelease> LocalReleases);

internal sealed record QssrLocalStatus(
    bool Installed,
    string? Path,
    long Size,
    string? Sha256,
    string? DefaultWeightSet,
    string? SourceGame);

internal sealed record KytyCheckInfo(
    string CurrentVersion,
    string? LatestVersion,
    string? Tag,
    string? Name,
    bool Prerelease,
    string? PublishedAt,
    string? HtmlUrl,
    string Notes,
    bool UpdateAvailable,
    string? AssetName,
    long AssetSize,
    string? AssetSha256,
    string? Error);

internal sealed record HelixCheckInfo(
    string? InstalledVersion,
    string? LatestVersion,
    string? Tag,
    string? Name,
    bool Prerelease,
    string? PublishedAt,
    string? HtmlUrl,
    string Notes,
    bool UpdateAvailable,
    bool DlssUpdateAvailable,
    string? AssetName,
    long AssetSize,
    string? AssetSha256,
    string? Error);

internal sealed record UpdateCheckResult(
    string CheckedAt,
    bool IncludePrereleases,
    KytyCheckInfo? Kyty,
    HelixCheckInfo? Helix,
    List<string> Errors);

internal sealed record UpdaterStatus(
    KytyLocalStatus Kyty,
    HelixLocalStatus Helix,
    ProtonStatus Proton,
    HelixToolsStatus Tools,
    UpdateCheckResult? LastCheck,
    QssrLocalStatus Qssr);

internal sealed record UpdateProgressEvent(
    string Event,
    string Stage,
    double? Percent,
    string Message,
    long? Downloaded,
    long? Total,
    string? Line);

internal sealed record UpdaterOperationResult(bool Ok, string? Error, JsonElement? Data);

internal static class UpdateService
{
    public static string? ResolveScriptPath()
    {
        if (Environment.GetEnvironmentVariable("KYTYPS5_UPDATER_SCRIPT") is { Length: > 0 } explicitPath &&
            File.Exists(explicitPath))
            return explicitPath;

        var bundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        if (!string.IsNullOrEmpty(bundle))
        {
            foreach (var rel in new[] { "updater.py", "beta/packaging/updater.py" })
            {
                var p = Path.Combine(bundle, rel);
                if (File.Exists(p)) return p;
            }
        }

        // Source / unpacked tree traversal from launcher binary directory
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (var depth = 0; depth < 8 && dir is not null; depth++, dir = dir.Parent)
        {
            foreach (var rel in new[] { "updater.py", "packaging/updater.py", "beta/packaging/updater.py" })
            {
                var p = Path.Combine(dir.FullName, rel);
                if (File.Exists(p)) return p;
            }
        }
        return null;
    }

    public static (string PythonExe, bool Isolated) ResolvePython()
    {
        var bundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        if (!string.IsNullOrEmpty(bundle))
        {
            var bundledPy = Path.Combine(bundle, "bin", "python3");
            if (File.Exists(bundledPy)) return (bundledPy, true);
        }
        return ("python3", false);
    }

    public static async Task<UpdaterStatus> GetStatusAsync(CancellationToken ct = default)
    {
        var res = await RunCommandAsync(["status"], null, ct);
        if (!res.Ok || res.Data is null)
            throw new IOException(res.Error ?? "Could not inspect local update status.");
        return ParseStatus(res.Data.Value);
    }

    public static async Task<UpdateCheckResult> CheckUpdatesAsync(
        bool includePrereleases,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default)
    {
        var args = new List<string> { "check" };
        if (includePrereleases) args.Add("--include-prereleases");
        var res = await RunCommandAsync(args, progress, ct);
        if (!res.Ok || res.Data is null)
            throw new IOException(res.Error ?? "Update check failed.");
        return ParseCheck(res.Data.Value);
    }

    public static Task<UpdaterOperationResult> UpdateKytyAsync(
        bool includePrereleases,
        string? destDir,
        bool force,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default)
    {
        var args = new List<string> { "update-kyty" };
        if (includePrereleases) args.Add("--include-prereleases");
        if (!string.IsNullOrWhiteSpace(destDir)) { args.Add("--dest-dir"); args.Add(destDir); }
        if (force) args.Add("--force");
        return RunCommandAsync(args, progress, ct);
    }

    public static Task<UpdaterOperationResult> RollbackKytyAsync(
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["rollback-kyty"], progress, ct);

    public static Task<UpdaterOperationResult> RegisterProtonAsync(
        string protonPath,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["register-proton", "--path", protonPath], progress, ct);

    public static Task<UpdaterOperationResult> UpdateHelixAsync(
        string? zipPath,
        bool includePrereleases,
        bool buildDlss,
        bool vulkan,
        bool noCache,
        string? dlssDllPath,
        bool consentNvidia,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default)
    {
        var args = new List<string> { "update-helix" };
        if (!string.IsNullOrWhiteSpace(zipPath)) { args.Add("--zip"); args.Add(zipPath); }
        if (includePrereleases) args.Add("--include-prereleases");
        if (buildDlss) args.Add("--build-dlss");
        if (!vulkan) args.Add("--no-vulkan");
        if (noCache) args.Add("--no-cache");
        if (!string.IsNullOrWhiteSpace(dlssDllPath)) { args.Add("--dlss-dll"); args.Add(dlssDllPath); }
        if (consentNvidia) args.Add("--consent-nvidia");
        return RunCommandAsync(args, progress, ct);
    }

    public static Task<UpdaterOperationResult> ImportHelixDirAsync(
        string releaseDir,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["import-helix-dir", "--dir", releaseDir], progress, ct);

    public static Task<UpdaterOperationResult> RollbackHelixDlssAsync(
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["rollback-helix-dlss"], progress, ct);

    public static Task<UpdaterOperationResult> ImportQssrAsync(
        string sourcePath,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["import-qssr", "--source", sourcePath], progress, ct);

    public static Task<UpdaterOperationResult> RemoveQssrAsync(
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default) =>
        RunCommandAsync(["remove-qssr"], progress, ct);

    public static async Task<UpdaterOperationResult> RunCommandAsync(
        IEnumerable<string> commandArgs,
        IProgress<UpdateProgressEvent>? progress = null,
        CancellationToken ct = default)
    {
        var script = ResolveScriptPath();
        if (script is null)
            return new UpdaterOperationResult(false, "Updater script (updater.py) was not found in this package.", null);

        var (pythonExe, isolated) = ResolvePython();
        var psi = new ProcessStartInfo(pythonExe)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };
        if (isolated) psi.ArgumentList.Add("-I");
        psi.ArgumentList.Add(script);
        psi.ArgumentList.Add("--json");
        foreach (var arg in commandArgs) psi.ArgumentList.Add(arg);

        using var proc = Process.Start(psi);
        if (proc is null)
            return new UpdaterOperationResult(false, "Could not launch the updater helper process.", null);

        using var reg = ct.Register(() =>
        {
            try { if (!proc.HasExited) proc.Kill(entireProcessTree: true); }
            catch (Exception) { }
        });

        var stderrTask = proc.StandardError.ReadToEndAsync();
        UpdaterOperationResult? finalResult = null;
        string? line;
        while ((line = await proc.StandardOutput.ReadLineAsync(ct)) is not null)
        {
            if (string.IsNullOrWhiteSpace(line)) continue;
            var parsed = ParseEventLine(line, out var opResult);
            if (opResult is not null) finalResult = opResult;
            else if (parsed is not null) progress?.Report(parsed);
        }
        await proc.WaitForExitAsync(ct);
        var stderr = (await stderrTask).Trim();

        if (ct.IsCancellationRequested)
            return new UpdaterOperationResult(false, "Cancelled.", null);

        if (finalResult is not null)
            return finalResult;

        return new UpdaterOperationResult(
            proc.ExitCode == 0,
            proc.ExitCode == 0 ? null : (stderr.Length > 0 ? stderr : $"Updater exited with code {proc.ExitCode}."),
            null);
    }

    public static UpdateProgressEvent? ParseEventLine(string jsonLine, out UpdaterOperationResult? result)
    {
        result = null;
        try
        {
            using var doc = JsonDocument.Parse(jsonLine);
            var root = doc.RootElement;
            var ev = Str(root, "event");
            if (ev == "result")
            {
                var ok = Bool(root, "ok");
                var err = StrOrNull(root, "error");
                JsonElement? data = root.TryGetProperty("data", out var d) ? d.Clone() : null;
                result = new UpdaterOperationResult(ok, err, data);
                return null;
            }
            if (ev is "stage" or "progress" or "log")
            {
                return new UpdateProgressEvent(
                    ev,
                    Str(root, "stage"),
                    DoubleOrNull(root, "percent"),
                    Str(root, "message"),
                    LongOrNull(root, "downloaded"),
                    LongOrNull(root, "total"),
                    StrOrNull(root, "line"));
            }
        }
        catch (JsonException)
        {
            return new UpdateProgressEvent("log", "", null, "", null, null, jsonLine);
        }
        return null;
    }

    public static UpdaterStatus ParseStatus(JsonElement root)
    {
        var k = root.GetProperty("kyty");
        var kyty = new KytyLocalStatus(
            Str(k, "version"),
            Str(k, "mode"),
            StrOrNull(k, "appimage_path"),
            StrOrNull(k, "appimage_target"),
            Bool(k, "writable"),
            Bool(k, "rollback_available"),
            StrOrNull(k, "rollback_version"),
            Str(k, "repo"));

        var h = root.GetProperty("helix");
        var helix = new HelixLocalStatus(
            Str(h, "repo"),
            StrOrNull(h, "installed_version"),
            Bool(h, "fsr4_installed"),
            LongOrNull(h, "fsr4_dx12_size") ?? 0,
            LongOrNull(h, "fsr4_vk_size") ?? 0,
            Bool(h, "dlss_installed"),
            LongOrNull(h, "dlss_size") ?? 0,
            IntOrZero(h, "dlss_shaders"),
            Bool(h, "dlss_vulkan"),
            StrOrNull(h, "dlss_version"),
            Bool(h, "dlss_rollback_available"),
            Bool(h, "build_cache_present"));

        var p = root.GetProperty("proton");
        var candidates = new List<ProtonCandidate>();
        if (p.TryGetProperty("candidates", out var candArr) && candArr.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in candArr.EnumerateArray())
                candidates.Add(new ProtonCandidate(
                    Str(item, "name"), Str(item, "path"), Str(item, "version"), Bool(item, "compatible")));
        }
        var proton = new ProtonStatus(Bool(p, "registered"), StrOrNull(p, "path"), StrOrNull(p, "version"), candidates);

        var t = root.GetProperty("helix_tools");
        var locals = new List<LocalHelixRelease>();
        if (t.TryGetProperty("local_releases", out var locArr) && locArr.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in locArr.EnumerateArray())
                locals.Add(new LocalHelixRelease(
                    Str(item, "tag"), Str(item, "path"), Bool(item, "has_fsr4"), Bool(item, "has_dlss"), Bool(item, "dlss_vulkan")));
        }
        var tools = new HelixToolsStatus(
            StrOrNull(t, "python_numpy"), StrOrNull(t, "dxc_win"), StrOrNull(t, "dxc_vk"), locals);

        UpdateCheckResult? lastCheck = null;
        if (root.TryGetProperty("last_check", out var lc) && lc.ValueKind == JsonValueKind.Object)
            lastCheck = ParseCheck(lc);

        QssrLocalStatus qssr = new(false, null, 0, null, null, null);
        if (root.TryGetProperty("qssr", out var q) && q.ValueKind == JsonValueKind.Object)
        {
            qssr = new QssrLocalStatus(
                Bool(q, "installed"),
                StrOrNull(q, "path"),
                LongOrNull(q, "size") ?? 0,
                StrOrNull(q, "sha256"),
                StrOrNull(q, "default_weight_set"),
                StrOrNull(q, "source_game"));
        }

        return new UpdaterStatus(kyty, helix, proton, tools, lastCheck, qssr);
    }

    public static UpdateCheckResult ParseCheck(JsonElement root)
    {
        KytyCheckInfo? kyty = null;
        if (root.TryGetProperty("kyty", out var k) && k.ValueKind == JsonValueKind.Object)
        {
            kyty = new KytyCheckInfo(
                Str(k, "current_version"),
                StrOrNull(k, "latest_version"),
                StrOrNull(k, "tag"),
                StrOrNull(k, "name"),
                Bool(k, "prerelease"),
                StrOrNull(k, "published_at"),
                StrOrNull(k, "html_url"),
                Str(k, "notes"),
                Bool(k, "update_available"),
                StrOrNull(k, "asset_name"),
                LongOrNull(k, "asset_size") ?? 0,
                StrOrNull(k, "asset_sha256"),
                StrOrNull(k, "error"));
        }

        HelixCheckInfo? helix = null;
        if (root.TryGetProperty("helix", out var h) && h.ValueKind == JsonValueKind.Object)
        {
            helix = new HelixCheckInfo(
                StrOrNull(h, "installed_version"),
                StrOrNull(h, "latest_version"),
                StrOrNull(h, "tag"),
                StrOrNull(h, "name"),
                Bool(h, "prerelease"),
                StrOrNull(h, "published_at"),
                StrOrNull(h, "html_url"),
                Str(h, "notes"),
                Bool(h, "update_available"),
                Bool(h, "dlss_update_available"),
                StrOrNull(h, "asset_name"),
                LongOrNull(h, "asset_size") ?? 0,
                StrOrNull(h, "asset_sha256"),
                StrOrNull(h, "error"));
        }

        var errors = new List<string>();
        if (root.TryGetProperty("errors", out var errArr) && errArr.ValueKind == JsonValueKind.Array)
            foreach (var e in errArr.EnumerateArray())
                if (e.ValueKind == JsonValueKind.String && e.GetString() is { Length: > 0 } s)
                    errors.Add(s);

        return new UpdateCheckResult(
            Str(root, "checked_at"),
            Bool(root, "include_prereleases"),
            kyty,
            helix,
            errors);
    }

    public static string FormatSize(long bytes)
    {
        var inv = System.Globalization.CultureInfo.InvariantCulture;
        if (bytes <= 0) return "0 B";
        if (bytes >= 1024L * 1024L * 1024L) return string.Format(inv, "{0:0.00} GiB", bytes / (1024.0 * 1024.0 * 1024.0));
        if (bytes >= 1024L * 1024L) return string.Format(inv, "{0:0.0} MiB", bytes / (1024.0 * 1024.0));
        if (bytes >= 1024L) return string.Format(inv, "{0:0.0} KiB", bytes / 1024.0);
        return $"{bytes} B";
    }

    private static string Str(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    private static string? StrOrNull(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.String && v.GetString() is { Length: > 0 } s ? s : null;

    private static bool Bool(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.True;

    private static long? LongOrNull(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt64(out var n) ? n : null;

    private static int IntOrZero(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out var n) ? n : 0;

    private static double? DoubleOrNull(JsonElement el, string prop) =>
        el.TryGetProperty(prop, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetDouble(out var n) ? n : null;
}
