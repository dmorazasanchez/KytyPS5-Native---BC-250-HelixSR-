using System.Diagnostics;
using System.Text.Json;

namespace KytyPS5;

/// <summary>
/// Per-game zswap shrinker policy resolution and host/helper status probing.
/// The underlying kernel control (/sys/module/zswap/parameters/shrinker_enabled) is global,
/// not process-local; actual runtime writes and restoration are performed by the narrowly scoped
/// opt-in privileged helper (kyty-zswap-helper) via kyty-zswap-lease.
/// </summary>
internal static class ZswapShrinker
{
    public const string OptionId = "zswap_shrinker";
    public static readonly string[] Choices = ["auto", "enabled", "disabled"];

    public sealed record Resolution(string Policy, string Desired, bool Provisional, string Summary);

    public sealed record Status(
        string KernelStatus,
        string HostZswapEnabled,
        string HostShrinker,
        bool HelperConnected,
        string HelperStatus,
        bool HelperAvailable,
        string HelperReason,
        int ActiveLeases,
        string? ActiveValue,
        string? SavedBaseline);

    public static string Normalize(string? value) => value?.Trim().ToLowerInvariant() switch
    {
        "enabled" => "enabled",
        "disabled" => "disabled",
        _ => "auto",
    };

    public static string ChoiceLabel(string? value) => Normalize(value) switch
    {
        "enabled" => "Enabled",
        "disabled" => "Disabled",
        _ => "Auto",
    };

    /// <summary>
    /// Single source of truth mirroring tools/bc250-zswap/kyty-zswap-lease.c:
    ///   Auto:
    ///     PPSA26344 (Ghost of Yotei) -> Enabled (Y)
    ///     PPSA01341, PPSA01342 (Demon's Souls, provisional) -> Enabled (Y)
    ///     PPSA03671 (Marvel's Wolverine, provisional) -> Enabled (Y)
    ///     PPSA38500 (PPSA38500) -> Disabled (N)
    ///     Other titles / global -> Unchanged (keep existing host policy)
    /// </summary>
    public static Resolution Resolve(string? policy, string? titleId)
    {
        var norm = Normalize(policy);
        if (norm == "enabled")
            return new(norm, "Y", false, "Enabled (Y) during play, then restored");
        if (norm == "disabled")
            return new(norm, "N", false, "Disabled (N) during play, then restored");
        return titleId switch
        {
            "PPSA26344" => new(norm, "Y", false, "Auto → Enabled (Y) for Ghost of Yotei"),
            "PPSA01341" or "PPSA01342" => new(norm, "Y", true, "Auto → Enabled (Y, provisional) for Demon's Souls"),
            "PPSA03671" => new(norm, "Y", true, "Auto → Enabled (Y, provisional) for Marvel's Wolverine"),
            "PPSA38500" => new(norm, "N", false, "Auto → Disabled (N) for PPSA38500"),
            _ => new(norm, "unchanged", false, "Auto → Unchanged (keeps existing host policy)"),
        };
    }

    public static Status ProbeStatus(string? policy = "auto", string? titleId = null, string? socketOverride = null)
    {
        var bundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        var tool = string.IsNullOrEmpty(bundle) ? null : Path.Combine(bundle, "bin", "kyty-zswap-lease");
        if (tool is not null && File.Exists(tool))
        {
            try
            {
                var info = new ProcessStartInfo(tool)
                {
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                };
                info.ArgumentList.Add("--status");
                info.ArgumentList.Add("--policy");
                info.ArgumentList.Add(Normalize(policy));
                if (!string.IsNullOrWhiteSpace(titleId))
                {
                    info.ArgumentList.Add("--title");
                    info.ArgumentList.Add(titleId);
                }
                if (!string.IsNullOrWhiteSpace(socketOverride))
                {
                    info.ArgumentList.Add("--socket");
                    info.ArgumentList.Add(socketOverride);
                }
                using var proc = Process.Start(info);
                if (proc is not null)
                {
                    var stdout = proc.StandardOutput.ReadToEnd();
                    if (proc.WaitForExit(1500) && proc.ExitCode == 0 && !string.IsNullOrWhiteSpace(stdout))
                        return ParseStatusJson(stdout);
                    try { if (!proc.HasExited) proc.Kill(); } catch (Exception) { }
                }
            }
            catch (Exception) { /* Fall through to direct read-only sysfs probe. */ }
        }
        return ProbeDirectSysfs();
    }

    internal static Status ParseStatusJson(string json)
    {
        using var doc = JsonDocument.Parse(json);
        var root = doc.RootElement;
        string Str(JsonElement el, string name, string fallback = "?") =>
            el.TryGetProperty(name, out var p) && p.ValueKind == JsonValueKind.String ? p.GetString() ?? fallback : fallback;
        bool Bool(JsonElement el, string name) =>
            el.TryGetProperty(name, out var p) && p.ValueKind == JsonValueKind.True;

        var helperConnected = Bool(root, "helper_connected");
        var helperAvail = false;
        var helperReason = Str(root, "helper_status", "helper_not_installed");
        var leases = 0;
        string? activeVal = null;
        string? baseline = null;
        if (root.TryGetProperty("helper", out var h) && h.ValueKind == JsonValueKind.Object)
        {
            helperAvail = Bool(h, "available");
            helperReason = Str(h, "reason", helperReason);
            if (h.TryGetProperty("active_leases", out var al) && al.TryGetInt32(out var n)) leases = n;
            if (h.TryGetProperty("active_value", out var av) && av.ValueKind == JsonValueKind.String) activeVal = av.GetString();
            if (h.TryGetProperty("saved_baseline", out var bl) && bl.ValueKind == JsonValueKind.String) baseline = bl.GetString();
        }
        return new Status(
            Str(root, "kernel_status", "unknown"),
            Str(root, "host_zswap_enabled"),
            Str(root, "host_shrinker"),
            helperConnected,
            Str(root, "helper_status", "helper_not_installed"),
            helperAvail,
            helperReason,
            leases,
            activeVal,
            baseline);
    }

    internal static Status ProbeDirectSysfs(
        string enabledPath = "/sys/module/zswap/parameters/enabled",
        string shrinkerPath = "/sys/module/zswap/parameters/shrinker_enabled",
        string socketPath = "/run/kyty-zswap-helper/control.sock")
    {
        static string ReadChar(string path)
        {
            try
            {
                var t = File.ReadAllText(path).Trim();
                if (t.Length == 0) return "?";
                return t[0] is 'Y' or 'y' or '1' ? "Y" : t[0] is 'N' or 'n' or '0' ? "N" : "?";
            }
            catch (Exception) { return "?"; }
        }
        var hasShrinker = File.Exists(shrinkerPath);
        var en = ReadChar(enabledPath);
        var sh = hasShrinker ? ReadChar(shrinkerPath) : "?";
        var kernelStatus = !hasShrinker ? "unsupported_kernel" : en == "N" ? "zswap_disabled" : sh == "?" ? "sysfs_unreadable" : "ok";
        var sockExists = File.Exists(socketPath);
        return new Status(kernelStatus, en, sh, false, sockExists ? "helper_unreachable" : "helper_not_installed",
            false, sockExists ? "helper_unreachable" : "helper_not_installed", 0, null, null);
    }

    public static (string Badge, string Detail) FormatUiStatus(string? policy, string? titleId, Status status)
    {
        var res = Resolve(policy, titleId);
        if (status.KernelStatus == "unsupported_kernel")
            return ("Unsupported kernel", $"{res.Summary}\nThis kernel does not expose /sys/module/zswap/parameters/shrinker_enabled; host policy stays unchanged.");
        if (status.KernelStatus == "zswap_disabled")
            return ("Zswap disabled", $"{res.Summary}\nHost zswap is currently disabled (enabled=N); shrinker control is inactive.");

        var hostPart = $"Host now: zswap={status.HostZswapEnabled}, shrinker={status.HostShrinker}";
        if (status.ActiveLeases > 0)
        {
            var leasePart = $"Active lease: {status.ActiveLeases} holder(s), shrinker={status.ActiveValue ?? status.HostShrinker} (baseline {status.SavedBaseline ?? "?"})";
            var badge = res.Desired != "unchanged" && status.ActiveValue is not null && res.Desired != status.ActiveValue
                ? "Busy (conflict)"
                : "Lease active";
            return (badge, $"{res.Summary}\n{hostPart}  ·  {leasePart}");
        }
        if (status.HelperConnected && status.HelperAvailable)
        {
            var badge = res.Desired == "unchanged" ? $"Host ({status.HostShrinker})" : "Helper ready";
            return (badge, $"{res.Summary}\n{hostPart}  ·  Helper: installed & ready (global setting restored on exit/crash).");
        }
        var helperHint = status.HelperStatus switch
        {
            "helper_permission_denied" => "Helper socket permission denied (check render/user group membership).",
            "permission_denied" => "Helper cannot write shrinker_enabled (check service permissions).",
            _ => "Opt-in helper not installed — run AppRun --install-zswap-helper to enable per-game switching.",
        };
        var fallbackBadge = res.Desired == "unchanged"
            ? $"Host ({status.HostShrinker})"
            : res.Desired == status.HostShrinker ? $"Already {status.HostShrinker}" : "Helper not installed";
        return (fallbackBadge, $"{res.Summary}\n{hostPart}  ·  {helperHint}");
    }
}
