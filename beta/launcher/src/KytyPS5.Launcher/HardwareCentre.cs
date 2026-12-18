using System.Diagnostics;
using System.Globalization;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace KytyPS5;

internal sealed record SensorReading(
    string Category,
    string Name,
    string Source,
    string DisplayValue,
    double? NumericValue,
    string Unit,
    bool Available,
    string? Note = null);

internal sealed record FanReading(
    string Name,
    string Source,
    int? Rpm,
    int? PwmPercent,
    string Mode,
    bool Writable);

internal sealed record CpuTelemetry(
    int LogicalCpus,
    string VariantLabel,
    string? Driver,
    string? Governor,
    int? ActualAvgMHz,
    int? ActualMinMHz,
    int? ActualMaxMHz,
    int? LimitMinMHz,
    int? LimitMaxMHz,
    int? BiosLimitMHz,
    long? ThrottleEvents,
    bool Available);

internal sealed record GpuTelemetry(
    string? CardName,
    string? PciDeviceId,
    string? VbiosVersion,
    int? ActualClockMHz,
    bool ActualClockReliable,
    string ActualClockNote,
    int? OdRangeMinMHz,
    int? OdRangeMaxMHz,
    int? OdRangeMinMv,
    int? OdRangeMaxMv,
    int? BusyPercent,
    string? PowerDpmLevel,
    bool IsBc250);

internal sealed record ThrottlingSummary(
    string Status,
    bool Active,
    List<string> Evidence);

internal sealed record MemoryTelemetry(
    long RamTotalBytes,
    long RamAvailableBytes,
    long SwapTotalBytes,
    long SwapFreeBytes,
    long VramUsedBytes,
    long VramTotalBytes,
    long VisVramUsedBytes,
    long VisVramTotalBytes,
    long GttUsedBytes,
    long GttTotalBytes,
    string ZswapEnabled,
    string ZswapShrinker,
    string ZswapCompressor,
    string ZswapMaxPoolPercent,
    long? ZswapStoredBytes);

internal sealed record DoctorFinding(
    string Id,
    string Title,
    string Status, // "ok" | "warn" | "info" | "unavailable"
    string Value,
    string Recommendation);

internal sealed record SystemCapabilities(
    string KernelRelease,
    string MesaVersion,
    string VulkanSummary,
    int? ComputeUnits,
    string? GfxTargetVersion,
    Dictionary<string, string> AmdgpuParams,
    List<DoctorFinding> Findings);

internal sealed record GovernorSnapshot(
    bool PerformanceModeEnabled,
    int MinMHz,
    int MaxMHz,
    int TempThrottlingC,
    int TempRecoveryC,
    string CapturedAt);

internal sealed record GovernorStatus(
    bool Available,
    bool CanControl,
    string Source,
    bool? PerformanceModeEnabled,
    int? AllowedMinMHz,
    int? AllowedMaxMHz,
    int? InitialMinMHz,
    int? InitialMaxMHz,
    int? CurrentMinMHz,
    int? CurrentMaxMHz,
    double? LoadTargetMin,
    double? LoadTargetMax,
    int? TempThrottlingC,
    int? TempRecoveryC,
    string? Note);

internal sealed record HardwareSnapshot(
    string CapturedAt,
    CpuTelemetry Cpu,
    GpuTelemetry Gpu,
    List<SensorReading> Sensors,
    List<FanReading> Fans,
    ThrottlingSummary Throttling,
    MemoryTelemetry Memory,
    SystemCapabilities Capabilities,
    GovernorStatus Governor);

internal sealed record GovernorCommandResult(bool Ok, string Message);

internal delegate (int ExitCode, string StdOut, string StdErr) ProcessRunner(string exe, IReadOnlyList<string> args, int timeoutMs);

internal sealed record HardwareProbeEnvironment(
    string SysRoot,
    string ProcRoot,
    string EtcRoot,
    string StateRoot,
    ProcessRunner Runner);

internal static class HardwareCentre
{
    public const string GovernorService = "com.cyanskillfish.Governor";
    public const string GovernorObjectPath = "/com/cyanskillfish/Governor";
    public const string GovernorPerfInterface = "com.cyanskillfish.Governor.PerformanceMode";
    public const string GovernorRangeInterface = "com.cyanskillfish.Governor.Range";
    public const string GovernorRangeAllowedPath = "/com/cyanskillfish/Governor/Range/Allowed";
    public const string GovernorRangeInitialPath = "/com/cyanskillfish/Governor/Range/Initial";
    public const string GovernorRangeCurrentPath = "/com/cyanskillfish/Governor/Range/Current";

    private static readonly HashSet<string> Bc250PciIds = new(StringComparer.OrdinalIgnoreCase)
        { "0x13fe", "0x13f9", "0x13da" };

    public static HardwareProbeEnvironment DefaultEnvironment() => new(
        "/sys",
        "/proc",
        "/etc",
        Environment.GetEnvironmentVariable("KYTYPS5_STATE_ROOT")
            ?? Path.Combine(
                Environment.GetEnvironmentVariable("XDG_STATE_HOME")
                    ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "state"),
                "KytyPS5-Beta"),
        RunProcess);

    public static HardwareSnapshot Probe(HardwareProbeEnvironment? env = null)
    {
        var e = env ?? DefaultEnvironment();
        var cpu = ProbeCpu(e);
        var governor = ProbeGovernor(e);
        var gpu = ProbeGpu(e, governor);
        var (sensors, fans) = ProbeHwmon(e, gpu);
        var memory = ProbeMemory(e, gpu.CardName);
        var throttling = EvaluateThrottling(e, cpu, gpu, sensors, governor);
        var caps = ProbeCapabilities(e, cpu, memory, governor);
        return new HardwareSnapshot(
            DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
            cpu, gpu, sensors, fans, throttling, memory, caps, governor);
    }

    public static GovernorSnapshot? LoadPreviousGovernorSnapshot(HardwareProbeEnvironment? env = null)
    {
        var e = env ?? DefaultEnvironment();
        var path = Path.Combine(e.StateRoot, "governor-previous.json");
        if (!File.Exists(path)) return null;
        try { return JsonSerializer.Deserialize<GovernorSnapshot>(File.ReadAllText(path)); }
        catch { return null; }
    }

    public static void SavePreviousGovernorSnapshotIfMissing(GovernorStatus status, HardwareProbeEnvironment? env = null)
    {
        if (!status.Available || status.CurrentMinMHz is null || status.CurrentMaxMHz is null) return;
        var e = env ?? DefaultEnvironment();
        var path = Path.Combine(e.StateRoot, "governor-previous.json");
        if (File.Exists(path)) return;
        SavePreviousGovernorSnapshot(status, e);
    }

    public static void SavePreviousGovernorSnapshot(GovernorStatus status, HardwareProbeEnvironment? env = null)
    {
        if (!status.Available || status.CurrentMinMHz is null || status.CurrentMaxMHz is null) return;
        var e = env ?? DefaultEnvironment();
        Directory.CreateDirectory(e.StateRoot);
        var snap = new GovernorSnapshot(
            status.PerformanceModeEnabled ?? false,
            status.CurrentMinMHz.Value,
            status.CurrentMaxMHz.Value,
            status.TempThrottlingC ?? 90,
            status.TempRecoveryC ?? 85,
            DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture));
        var path = Path.Combine(e.StateRoot, "governor-previous.json");
        File.WriteAllText(path + ".tmp", JsonSerializer.Serialize(snap, new JsonSerializerOptions { WriteIndented = true }));
        File.Move(path + ".tmp", path, true);
    }

    public static GovernorCommandResult SetPerformanceMode(
        bool allowControl,
        bool enabled,
        HardwareProbeEnvironment? env = null)
    {
        if (!allowControl)
            return new(false, "Governor controls are locked (read-only mode). Enable bounded governor controls first.");
        var e = env ?? DefaultEnvironment();
        var status = ProbeGovernor(e);
        if (!status.Available || !status.CanControl)
            return new(false, status.Note ?? "cyan-skillfish-governor D-Bus service is not available.");
        SavePreviousGovernorSnapshotIfMissing(status, e);

        var (code, _, err) = CallDbusSetProperty(e, GovernorObjectPath, GovernorPerfInterface, "Enabled", "b", enabled ? "true" : "false");
        return code == 0
            ? new(true, enabled ? "Governor Performance Mode enabled." : "Governor Performance Mode disabled.")
            : new(false, $"Governor D-Bus rejected Enabled={enabled}: {(string.IsNullOrWhiteSpace(err) ? $"exit {code}" : err.Trim())}");
    }

    public static GovernorCommandResult ApplyGovernorRange(
        bool allowControl,
        int minMHz,
        int maxMHz,
        HardwareProbeEnvironment? env = null)
    {
        if (!allowControl)
            return new(false, "Governor controls are locked (read-only mode). Enable bounded governor controls first.");
        var e = env ?? DefaultEnvironment();
        var status = ProbeGovernor(e);
        if (!status.Available || !status.CanControl)
            return new(false, status.Note ?? "cyan-skillfish-governor D-Bus service is not available.");
        if (status.AllowedMinMHz is not { } allowedMin || status.AllowedMaxMHz is not { } allowedMax || allowedMin <= 0 || allowedMax < allowedMin)
            return new(false, "Allowed frequency bounds could not be verified from governor D-Bus; refusing write.");
        if (minMHz < allowedMin || maxMHz > allowedMax || minMHz > maxMHz)
            return new(false, $"Requested range {minMHz}–{maxMHz} MHz is outside governor Allowed bounds ({allowedMin}–{allowedMax} MHz).");

        SavePreviousGovernorSnapshotIfMissing(status, e);
        var (code, _, err) = CallDbusMethod(e, GovernorObjectPath, GovernorPerfInterface, "SetRange", "uu",
            minMHz.ToString(CultureInfo.InvariantCulture), maxMHz.ToString(CultureInfo.InvariantCulture));
        return code == 0
            ? new(true, $"Applied bounded GPU range {minMHz}–{maxMHz} MHz (within Allowed {allowedMin}–{allowedMax} MHz).")
            : new(false, $"Governor D-Bus SetRange failed: {(string.IsNullOrWhiteSpace(err) ? $"exit {code}" : err.Trim())}");
    }

    public static GovernorCommandResult ApplyGovernorTemperatureThresholds(
        bool allowControl,
        int throttlingC,
        int recoveryC,
        HardwareProbeEnvironment? env = null)
    {
        if (!allowControl)
            return new(false, "Governor controls are locked (read-only mode). Enable bounded governor controls first.");
        if (throttlingC < 60 || throttlingC > 95 || recoveryC < 50 || recoveryC > throttlingC - 3)
            return new(false, $"Temperature thresholds ({throttlingC}°C throttle / {recoveryC}°C recovery) are outside safe bounds (60–95°C, recovery at least 3°C below throttle).");
        var e = env ?? DefaultEnvironment();
        var status = ProbeGovernor(e);
        if (!status.Available || !status.CanControl)
            return new(false, status.Note ?? "cyan-skillfish-governor D-Bus service is not available.");

        SavePreviousGovernorSnapshotIfMissing(status, e);
        var (code, _, err) = CallDbusMethod(e, GovernorObjectPath, GovernorPerfInterface, "SetTemperatureThresholds", "uu",
            throttlingC.ToString(CultureInfo.InvariantCulture), recoveryC.ToString(CultureInfo.InvariantCulture));
        return code == 0
            ? new(true, $"Applied temperature thresholds: throttle {throttlingC}°C, recovery {recoveryC}°C.")
            : new(false, $"Governor D-Bus SetTemperatureThresholds failed: {(string.IsNullOrWhiteSpace(err) ? $"exit {code}" : err.Trim())}");
    }

    public static GovernorCommandResult RestoreGovernorInitial(bool allowControl, HardwareProbeEnvironment? env = null)
    {
        if (!allowControl)
            return new(false, "Governor controls are locked (read-only mode).");
        var e = env ?? DefaultEnvironment();
        var status = ProbeGovernor(e);
        if (!status.Available || !status.CanControl)
            return new(false, status.Note ?? "cyan-skillfish-governor D-Bus service is not available.");
        if (status.InitialMinMHz is not { } initMin || status.InitialMaxMHz is not { } initMax)
            return new(false, "Initial governor range could not be read from D-Bus.");

        var r1 = CallDbusMethod(e, GovernorObjectPath, GovernorPerfInterface, "SetRange", "uu",
            initMin.ToString(CultureInfo.InvariantCulture), initMax.ToString(CultureInfo.InvariantCulture));
        var r2 = CallDbusSetProperty(e, GovernorObjectPath, GovernorPerfInterface, "Enabled", "b", "false");
        return r1.ExitCode == 0 && r2.ExitCode == 0
            ? new(true, $"Restored governor Initial startup defaults ({initMin}–{initMax} MHz, Performance Mode Off).")
            : new(false, $"Restore Initial partially failed: {r1.StdErr} {r2.StdErr}".Trim());
    }

    public static GovernorCommandResult RestoreGovernorPrevious(bool allowControl, HardwareProbeEnvironment? env = null)
    {
        if (!allowControl)
            return new(false, "Governor controls are locked (read-only mode).");
        var e = env ?? DefaultEnvironment();
        var prev = LoadPreviousGovernorSnapshot(e);
        if (prev is null)
            return new(false, "No previous governor snapshot is saved yet.");
        var status = ProbeGovernor(e);
        if (!status.Available || !status.CanControl)
            return new(false, status.Note ?? "cyan-skillfish-governor D-Bus service is not available.");
        if (status.AllowedMinMHz is { } amin && status.AllowedMaxMHz is { } amax &&
            (prev.MinMHz < amin || prev.MaxMHz > amax || prev.MinMHz > prev.MaxMHz))
            return new(false, $"Saved previous range ({prev.MinMHz}–{prev.MaxMHz} MHz) exceeds current Allowed bounds ({amin}–{amax} MHz).");

        var r1 = CallDbusMethod(e, GovernorObjectPath, GovernorPerfInterface, "SetRange", "uu",
            prev.MinMHz.ToString(CultureInfo.InvariantCulture), prev.MaxMHz.ToString(CultureInfo.InvariantCulture));
        var r2 = CallDbusSetProperty(e, GovernorObjectPath, GovernorPerfInterface, "Enabled", "b",
            prev.PerformanceModeEnabled ? "true" : "false");
        (int ExitCode, string StdOut, string StdErr) r3 =
            prev.TempThrottlingC >= 60 && prev.TempRecoveryC >= 50 && prev.TempRecoveryC <= prev.TempThrottlingC - 3
                ? CallDbusMethod(e, GovernorObjectPath, GovernorPerfInterface, "SetTemperatureThresholds", "uu",
                    prev.TempThrottlingC.ToString(CultureInfo.InvariantCulture),
                    prev.TempRecoveryC.ToString(CultureInfo.InvariantCulture))
                : (0, "", "");
        return r1.ExitCode == 0 && r2.ExitCode == 0 && r3.ExitCode == 0
            ? new(true, $"Restored previous governor state ({prev.MinMHz}–{prev.MaxMHz} MHz, Perf={(prev.PerformanceModeEnabled ? "On" : "Off")}).")
            : new(false, $"Restore Previous failed: {r1.StdErr} {r2.StdErr} {r3.StdErr}".Trim());
    }

    // ---- Probes ----

    private static CpuTelemetry ProbeCpu(HardwareProbeEnvironment e)
    {
        var cpuBase = Path.Combine(e.SysRoot, "devices", "system", "cpu");
        var curFreqs = new List<int>();
        var minLimits = new List<int>();
        var maxLimits = new List<int>();
        int? biosLimit = null;
        string? driver = null;
        string? governor = null;
        long? throttleSum = null;
        var logical = 0;

        if (Directory.Exists(cpuBase))
        {
            foreach (var dir in Directory.EnumerateDirectories(cpuBase, "cpu*"))
            {
                var name = Path.GetFileName(dir);
                if (name.Length <= 3 || !name[3..].All(char.IsDigit)) continue;
                logical++;
                var cf = Path.Combine(dir, "cpufreq");
                if (Directory.Exists(cf))
                {
                    driver ??= ReadTrim(Path.Combine(cf, "scaling_driver"));
                    governor ??= ReadTrim(Path.Combine(cf, "scaling_governor"));
                    if (ReadInt(Path.Combine(cf, "scaling_cur_freq")) is { } cur ||
                        ReadInt(Path.Combine(cf, "cpuinfo_cur_freq")) is { } cur2 && (cur = cur2) > 0)
                        if (cur > 0) curFreqs.Add((int)Math.Round(cur / 1000.0));
                    if (ReadInt(Path.Combine(cf, "scaling_min_freq")) is { } mn && mn > 0)
                        minLimits.Add((int)Math.Round(mn / 1000.0));
                    if (ReadInt(Path.Combine(cf, "scaling_max_freq")) is { } mx && mx > 0)
                        maxLimits.Add((int)Math.Round(mx / 1000.0));
                    if (biosLimit is null && ReadInt(Path.Combine(cf, "bios_limit")) is { } bl && bl > 0)
                        biosLimit = (int)Math.Round(bl / 1000.0);
                }
                var ttDir = Path.Combine(dir, "thermal_throttle");
                if (Directory.Exists(ttDir))
                {
                    if (ReadLong(Path.Combine(ttDir, "core_throttle_count")) is { } ctc)
                        throttleSum = (throttleSum ?? 0) + ctc;
                }
            }
        }
        if (logical == 0) logical = Environment.ProcessorCount;
        var variant = logical switch
        {
            12 => "12 threads (BC-250 6C/12T)",
            14 => "14 threads (BC-250 7C/14T)",
            16 => "16 threads (PS5-class 8C/16T)",
            _ => $"{logical} logical threads",
        };
        return new CpuTelemetry(
            logical,
            variant,
            driver,
            governor,
            curFreqs.Count > 0 ? (int)Math.Round(curFreqs.Average()) : null,
            curFreqs.Count > 0 ? curFreqs.Min() : null,
            curFreqs.Count > 0 ? curFreqs.Max() : null,
            minLimits.Count > 0 ? minLimits.Min() : null,
            maxLimits.Count > 0 ? maxLimits.Max() : null,
            biosLimit,
            throttleSum,
            curFreqs.Count > 0 || minLimits.Count > 0);
    }

    private static GovernorStatus ProbeGovernor(HardwareProbeEnvironment e)
    {
        var owner = e.Runner("busctl", ["--system", "call", "org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "NameHasOwner", "s", GovernorService], 1500);
        var hasOwner = owner.ExitCode == 0 && owner.StdOut.Contains("true", StringComparison.OrdinalIgnoreCase);

        if (!hasOwner)
        {
            // Fallback: check dbus-send if busctl is absent or returned non-zero
            var ds = e.Runner("dbus-send", ["--system", "--print-reply", "--dest=org.freedesktop.DBus",
                "/org/freedesktop/DBus", "org.freedesktop.DBus.NameHasOwner", $"string:{GovernorService}"], 1500);
            hasOwner = ds.ExitCode == 0 && ds.StdOut.Contains("boolean true", StringComparison.OrdinalIgnoreCase);
        }

        if (hasOwner)
        {
            var enabled = ParseDbusBool(GetDbusProperty(e, GovernorObjectPath, GovernorPerfInterface, "Enabled"));
            var loadMin = ParseDbusDouble(GetDbusProperty(e, GovernorObjectPath, GovernorPerfInterface, "LoadTargetMin"));
            var loadMax = ParseDbusDouble(GetDbusProperty(e, GovernorObjectPath, GovernorPerfInterface, "LoadTargetMax"));
            var tempThr = ParseDbusInt(GetDbusProperty(e, GovernorObjectPath, GovernorPerfInterface, "TemperatureThrottling"));
            var tempRec = ParseDbusInt(GetDbusProperty(e, GovernorObjectPath, GovernorPerfInterface, "TemperatureRecovery"));
            var allowMin = ParseDbusInt(GetDbusProperty(e, GovernorRangeAllowedPath, GovernorRangeInterface, "Min"));
            var allowMax = ParseDbusInt(GetDbusProperty(e, GovernorRangeAllowedPath, GovernorRangeInterface, "Max"));
            var initMin = ParseDbusInt(GetDbusProperty(e, GovernorRangeInitialPath, GovernorRangeInterface, "Min"));
            var initMax = ParseDbusInt(GetDbusProperty(e, GovernorRangeInitialPath, GovernorRangeInterface, "Max"));
            var curMin = ParseDbusInt(GetDbusProperty(e, GovernorRangeCurrentPath, GovernorRangeInterface, "Min"));
            var curMax = ParseDbusInt(GetDbusProperty(e, GovernorRangeCurrentPath, GovernorRangeInterface, "Max"));

            var canControl = allowMin is > 0 && allowMax is > 0 && allowMax >= allowMin;
            return new GovernorStatus(
                Available: true,
                CanControl: canControl,
                Source: $"D-Bus ({GovernorService})",
                PerformanceModeEnabled: enabled,
                AllowedMinMHz: allowMin,
                AllowedMaxMHz: allowMax,
                InitialMinMHz: initMin,
                InitialMaxMHz: initMax,
                CurrentMinMHz: curMin,
                CurrentMaxMHz: curMax,
                LoadTargetMin: loadMin,
                LoadTargetMax: loadMax,
                TempThrottlingC: tempThr,
                TempRecoveryC: tempRec,
                Note: canControl ? null : "Governor D-Bus reachable, but Allowed bounds could not be parsed.");
        }

        // Graceful fallback: read static config.toml if present (strictly read-only, never writable)
        foreach (var cfgRel in new[] { "cyan-skillfish-governor-smu/config.toml", "cyan-skillfish-governor/config.toml" })
        {
            var cfgPath = Path.Combine(e.EtcRoot, cfgRel);
            if (!File.Exists(cfgPath)) continue;
            var text = ReadAllTextSafe(cfgPath);
            if (text is null) continue;
            var (cfgMin, cfgMax, thr, rec, fixFreq) = ParseGovernorConfig(text);
            var note = owner.StdErr.Contains("No such file", StringComparison.OrdinalIgnoreCase)
                ? "System D-Bus unreachable from this environment; showing read-only config.toml values."
                : "cyan-skillfish-governor D-Bus service not running; showing read-only config.toml values.";
            if (fixFreq == false) note += " (fix-freq=false)";
            return new GovernorStatus(
                Available: false,
                CanControl: false,
                Source: $"Config only ({cfgRel})",
                PerformanceModeEnabled: null,
                AllowedMinMHz: cfgMin,
                AllowedMaxMHz: cfgMax,
                InitialMinMHz: cfgMin,
                InitialMaxMHz: cfgMax,
                CurrentMinMHz: null,
                CurrentMaxMHz: null,
                LoadTargetMin: null,
                LoadTargetMax: null,
                TempThrottlingC: thr,
                TempRecoveryC: rec,
                Note: note);
        }

        return new GovernorStatus(
            Available: false,
            CanControl: false,
            Source: "Unavailable",
            PerformanceModeEnabled: null,
            AllowedMinMHz: null,
            AllowedMaxMHz: null,
            InitialMinMHz: null,
            InitialMaxMHz: null,
            CurrentMinMHz: null,
            CurrentMaxMHz: null,
            LoadTargetMin: null,
            LoadTargetMax: null,
            TempThrottlingC: null,
            TempRecoveryC: null,
            Note: "cyan-skillfish-governor D-Bus service not detected.");
    }

    private static GpuTelemetry ProbeGpu(HardwareProbeEnvironment e, GovernorStatus governor)
    {
        var drmRoot = Path.Combine(e.SysRoot, "class", "drm");
        string? cardName = null;
        string? devPath = null;
        string? pciId = null;
        bool isBc250 = false;

        if (Directory.Exists(drmRoot))
        {
            foreach (var dir in Directory.EnumerateDirectories(drmRoot, "card*").OrderBy(x => x, StringComparer.Ordinal))
            {
                var name = Path.GetFileName(dir);
                if (name.Contains('-')) continue;
                var device = Path.Combine(dir, "device");
                if (!Directory.Exists(device)) continue;
                var vendor = ReadTrim(Path.Combine(device, "vendor"));
                var devId = ReadTrim(Path.Combine(device, "device"));
                if (string.Equals(vendor, "0x1002", StringComparison.OrdinalIgnoreCase))
                {
                    cardName = name;
                    devPath = device;
                    pciId = devId;
                    isBc250 = devId is not null && Bc250PciIds.Contains(devId);
                    if (isBc250) break;
                }
            }
        }

        if (devPath is null)
            return new GpuTelemetry(null, null, null, null, false, "No AMD GPU sysfs device found.", null, null, null, null, null, null, false);

        var vbios = ReadTrim(Path.Combine(devPath, "vbios_version"));
        var busy = ReadInt(Path.Combine(devPath, "gpu_busy_percent"));
        var dpmLevel = ReadTrim(Path.Combine(devPath, "power_dpm_force_performance_level"));

        // Parse OD_RANGE from pp_od_clk_voltage (reliable hardware bounds on BC-250)
        int? odMin = null, odMax = null, odVmin = null, odVmax = null;
        var odText = ReadAllTextSafe(Path.Combine(devPath, "pp_od_clk_voltage"));
        if (odText is not null)
        {
            var sclkM = Regex.Match(odText, @"SCLK:\s*(\d+)\s*Mhz\s+(\d+)\s*Mhz", RegexOptions.IgnoreCase);
            if (sclkM.Success) { odMin = int.Parse(sclkM.Groups[1].Value, CultureInfo.InvariantCulture); odMax = int.Parse(sclkM.Groups[2].Value, CultureInfo.InvariantCulture); }
            var vddcM = Regex.Match(odText, @"VDDC:\s*(\d+)\s*mV\s+(\d+)\s*mV", RegexOptions.IgnoreCase);
            if (vddcM.Success) { odVmin = int.Parse(vddcM.Groups[1].Value, CultureInfo.InvariantCulture); odVmax = int.Parse(vddcM.Groups[2].Value, CultureInfo.InvariantCulture); }
        }

        var ceilingMHz = Math.Max(odMax ?? 0, governor.AllowedMaxMHz ?? 0);
        if (ceilingMHz <= 0) ceilingMHz = 2500;
        var plausibleMax = ceilingMHz + 150;

        // Read hwmon freq1_input (Hz) and pp_dpm_sclk (*) with strict Cyan Skillfish sanity guards!
        int? hwmonMHz = null;
        var hwmonBase = Path.Combine(devPath, "hwmon");
        if (Directory.Exists(hwmonBase))
        {
            foreach (var h in Directory.EnumerateDirectories(hwmonBase, "hwmon*"))
            {
                if (ReadLong(Path.Combine(h, "freq1_input")) is { } hz && hz > 0)
                {
                    hwmonMHz = (int)Math.Round(hz / 1_000_000.0);
                    break;
                }
            }
        }

        int? dpmStarMHz = null;
        var dpmText = ReadAllTextSafe(Path.Combine(devPath, "pp_dpm_sclk"));
        if (dpmText is not null)
        {
            var m = Regex.Match(dpmText, @":\s*(\d+)\s*Mhz\s*\*", RegexOptions.IgnoreCase);
            if (m.Success) dpmStarMHz = int.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture);
        }

        int? actualClock = null;
        bool reliable = false;
        string clockNote;

        if (hwmonMHz is >= 100 && hwmonMHz <= plausibleMax)
        {
            // Check whether pp_dpm_sclk also looks bogus (Cyan Skillfish raw SMU register glitch)
            if (isBc250 && dpmStarMHz is > 3000)
            {
                // When cyan-skillfish-governor fix-freq=true is active, it overlays freq1_input via /dev/shm/patched_freq_metrics
                // even while pp_dpm_sclk remains raw. Check if config explicitly has fix-freq=false.
                var cfgFixFreq = CheckGovernorFixFreq(e);
                if (cfgFixFreq == false)
                {
                    actualClock = null;
                    reliable = false;
                    clockNote = $"Unavailable (raw Cyan Skillfish SMU read {hwmonMHz} MHz / pp_dpm_sclk {dpmStarMHz} MHz is unreliable with fix-freq=false)";
                }
                else
                {
                    actualClock = hwmonMHz;
                    reliable = true;
                    clockNote = "Live SMU clock via amdgpu hwmon";
                }
            }
            else
            {
                actualClock = hwmonMHz;
                reliable = true;
                clockNote = "Live clock via amdgpu hwmon";
            }
        }
        else if (dpmStarMHz is >= 100 && dpmStarMHz <= plausibleMax)
        {
            actualClock = dpmStarMHz;
            reliable = true;
            clockNote = "Live clock via pp_dpm_sclk";
        }
        else
        {
            var rawDesc = hwmonMHz is not null ? $"{hwmonMHz} MHz" : (dpmStarMHz is not null ? $"{dpmStarMHz} MHz" : "none");
            clockNote = isBc250
                ? $"Unavailable (raw Cyan Skillfish SMU clock '{rawDesc}' exceeds safe range ≤{plausibleMax} MHz; enable fix-freq in governor)"
                : $"Unavailable (raw reading '{rawDesc}')";
        }

        return new GpuTelemetry(cardName, pciId, vbios, actualClock, reliable, clockNote, odMin, odMax, odVmin, odVmax, busy, dpmLevel, isBc250);
    }

    private static (List<SensorReading> Sensors, List<FanReading> Fans) ProbeHwmon(HardwareProbeEnvironment e, GpuTelemetry gpu)
    {
        var sensors = new List<SensorReading>();
        var fans = new List<FanReading>();
        var hwmonRoot = Path.Combine(e.SysRoot, "class", "hwmon");
        if (!Directory.Exists(hwmonRoot)) return (sensors, fans);

        bool sawApuTemp = false, sawGpuVolt = false, sawGpuPower = false, sawGpuTemp = false;

        foreach (var dir in Directory.EnumerateDirectories(hwmonRoot, "hwmon*").OrderBy(x => x, StringComparer.Ordinal))
        {
            var chip = ReadTrim(Path.Combine(dir, "name")) ?? Path.GetFileName(dir);

            if (string.Equals(chip, "k10temp", StringComparison.OrdinalIgnoreCase))
            {
                if (ReadLong(Path.Combine(dir, "temp1_input")) is { } mc && mc > 0 && mc < 140_000)
                {
                    sawApuTemp = true;
                    var c = mc / 1000.0;
                    var lbl = ReadTrim(Path.Combine(dir, "temp1_label")) ?? "Tctl";
                    sensors.Add(new("Temperature", $"APU / CPU ({lbl})", "k10temp", FormatC(c), c, "°C", true));
                }
            }
            else if (string.Equals(chip, "bc250_vrm", StringComparison.OrdinalIgnoreCase))
            {
                AddVrmVolt(dir, "in0", "12V Input (VIN)", sensors);
                AddVrmVolt(dir, "in1", "CPU Core Voltage", sensors);
                if (AddVrmVolt(dir, "in2", "GPU Core Voltage", sensors)) sawGpuVolt = true;
                AddVrmCurr(dir, "curr1", "CPU Current", sensors);
                AddVrmCurr(dir, "curr2", "GPU Current", sensors);
                AddVrmPower(dir, "power1", "CPU Package Power", sensors);
                if (AddVrmPower(dir, "power2", "GPU Core Power", sensors)) sawGpuPower = true;
                AddVrmTemp(dir, "temp1", "CPU VRM Temp", sensors);
                if (AddVrmTemp(dir, "temp2", "GPU VRM Temp", sensors)) sawGpuTemp = true;
            }
            else if (string.Equals(chip, "amdgpu", StringComparison.OrdinalIgnoreCase))
            {
                // Strict sanity checks against Cyan Skillfish bogus SMU registers (42V, 356W, 0°C)
                if (ReadLong(Path.Combine(dir, "temp1_input")) is { } mc && mc > 1000 && mc < 140_000)
                {
                    sawGpuTemp = true;
                    var c = mc / 1000.0;
                    sensors.Add(new("Temperature", "GPU Edge Temp", "amdgpu", FormatC(c), c, "°C", true));
                }
                else
                {
                    sensors.Add(new("Temperature", "GPU Edge Temp", "amdgpu", "Unavailable", null, "°C", false,
                        gpu.IsBc250 ? "Cyan Skillfish amdgpu edge temp reports 0°C (use k10temp + bc250_vrm)" : "Sensor not reported"));
                }

                if (ReadLong(Path.Combine(dir, "in0_input")) is { } mv && mv >= 300 && mv <= 1800)
                {
                    sawGpuVolt = true;
                    sensors.Add(new("Voltage", "GPU VDDGFX", "amdgpu", $"{mv} mV", mv, "mV", true));
                }
                if (ReadLong(Path.Combine(dir, "power1_input")) is { } uw && uw > 0 && uw <= 260_000_000)
                {
                    sawGpuPower = true;
                    var w = uw / 1_000_000.0;
                    sensors.Add(new("Power", "GPU PPT Power", "amdgpu", FormatW(w), w, "W", true));
                }
            }
            else if (string.Equals(chip, "nvme", StringComparison.OrdinalIgnoreCase))
            {
                if (ReadLong(Path.Combine(dir, "temp1_input")) is { } mc && mc > 0 && mc < 120_000)
                {
                    var c = mc / 1000.0;
                    sensors.Add(new("Temperature", "NVMe SSD", "nvme", FormatC(c), c, "°C", true));
                }
            }
            else
            {
                // SuperIO (e.g. nct6686) fans and valid board temps
                for (var i = 1; i <= 10; i++)
                {
                    var fanPath = Path.Combine(dir, $"fan{i}_input");
                    if (!File.Exists(fanPath)) continue;
                    var rpm = ReadInt(fanPath);
                    var pwmPath = Path.Combine(dir, $"pwm{i}");
                    var pwmEnablePath = Path.Combine(dir, $"pwm{i}_enable");
                    var pwmRaw = ReadInt(pwmPath);
                    var pwmEn = ReadInt(pwmEnablePath);
                    // Skip disconnected 0-RPM headers unless manually configured active
                    if (rpm is null or 0) continue;
                    var label = ReadTrim(Path.Combine(dir, $"fan{i}_label")) ?? $"Fan #{i}";
                    var pct = pwmRaw is >= 0 and <= 255 ? (int)Math.Round(pwmRaw.Value * 100.0 / 255.0) : (int?)null;
                    var mode = pwmEn switch
                    {
                        0 => "Full speed",
                        1 => "Manual",
                        2 => "Auto (firmware/curve)",
                        _ => "Firmware",
                    };
                    var writable = IsFileWritableByCurrentUser(pwmPath) && IsFileWritableByCurrentUser(pwmEnablePath);
                    fans.Add(new FanReading(label, chip, rpm, pct, mode, writable));
                }

                for (var i = 1; i <= 8; i++)
                {
                    var tp = Path.Combine(dir, $"temp{i}_input");
                    if (!File.Exists(tp)) continue;
                    if (ReadLong(tp) is { } mc && mc > 5000 && mc < 130_000)
                    {
                        var label = ReadTrim(Path.Combine(dir, $"temp{i}_label")) ?? $"{chip} Temp #{i}";
                        var c = mc / 1000.0;
                        sensors.Add(new("Temperature", label, chip, FormatC(c), c, "°C", true));
                    }
                }
            }
        }

        if (!sawApuTemp) sensors.Add(new("Temperature", "APU / CPU Die Temp", "k10temp", "Unavailable", null, "°C", false, "k10temp sensor not detected"));
        if (!sawGpuVolt) sensors.Add(new("Voltage", "GPU Core Voltage", "bc250_vrm/amdgpu", "Unavailable", null, "mV", false, "No valid GPU voltage sensor"));
        if (!sawGpuPower) sensors.Add(new("Power", "GPU Power", "bc250_vrm/amdgpu", "Unavailable", null, "W", false, "No valid GPU power sensor"));
        if (!sawGpuTemp) sensors.Add(new("Temperature", "GPU VRM Temp", "bc250_vrm", "Unavailable", null, "°C", false, "No valid GPU temperature sensor"));

        return (sensors, fans);
    }

    private static MemoryTelemetry ProbeMemory(HardwareProbeEnvironment e, string? cardName)
    {
        long ramTotal = 0, ramAvail = 0, swapTotal = 0, swapFree = 0;
        var meminfo = ReadAllTextSafe(Path.Combine(e.ProcRoot, "meminfo"));
        if (meminfo is not null)
        {
            foreach (var line in meminfo.Split('\n'))
            {
                if (line.StartsWith("MemTotal:", StringComparison.Ordinal)) ramTotal = ParseMemInfoKb(line) * 1024L;
                else if (line.StartsWith("MemAvailable:", StringComparison.Ordinal)) ramAvail = ParseMemInfoKb(line) * 1024L;
                else if (line.StartsWith("SwapTotal:", StringComparison.Ordinal)) swapTotal = ParseMemInfoKb(line) * 1024L;
                else if (line.StartsWith("SwapFree:", StringComparison.Ordinal)) swapFree = ParseMemInfoKb(line) * 1024L;
            }
        }

        long vramUsed = 0, vramTotal = 0, visUsed = 0, visTotal = 0, gttUsed = 0, gttTotal = 0;
        if (cardName is not null)
        {
            var dev = Path.Combine(e.SysRoot, "class", "drm", cardName, "device");
            vramUsed = ReadLong(Path.Combine(dev, "mem_info_vram_used")) ?? 0;
            vramTotal = ReadLong(Path.Combine(dev, "mem_info_vram_total")) ?? 0;
            visUsed = ReadLong(Path.Combine(dev, "mem_info_vis_vram_used")) ?? 0;
            visTotal = ReadLong(Path.Combine(dev, "mem_info_vis_vram_total")) ?? 0;
            gttUsed = ReadLong(Path.Combine(dev, "mem_info_gtt_used")) ?? 0;
            gttTotal = ReadLong(Path.Combine(dev, "mem_info_gtt_total")) ?? 0;
        }

        var zswapBase = Path.Combine(e.SysRoot, "module", "zswap", "parameters");
        var zEnabled = ReadTrim(Path.Combine(zswapBase, "enabled")) ?? "Unavailable";
        var zShrinker = ReadTrim(Path.Combine(zswapBase, "shrinker_enabled")) ?? "Unavailable";
        var zComp = ReadTrim(Path.Combine(zswapBase, "compressor")) ?? "Unavailable";
        var zMaxPool = ReadTrim(Path.Combine(zswapBase, "max_pool_percent")) ?? "Unavailable";
        var zStored = ReadLong(Path.Combine(e.SysRoot, "kernel", "debug", "zswap", "stored_pages")) is { } sp ? sp * 4096L : (long?)null;

        return new MemoryTelemetry(ramTotal, ramAvail, swapTotal, swapFree, vramUsed, vramTotal, visUsed, visTotal,
            gttUsed, gttTotal, zEnabled, zShrinker, zComp, zMaxPool, zStored);
    }

    private static ThrottlingSummary EvaluateThrottling(
        HardwareProbeEnvironment e,
        CpuTelemetry cpu,
        GpuTelemetry gpu,
        List<SensorReading> sensors,
        GovernorStatus governor)
    {
        var evidence = new List<string>();
        bool active = false;

        var apuTemp = sensors.FirstOrDefault(s => s.Available && s.Source == "k10temp")?.NumericValue;
        if (apuTemp is { } t && governor.TempThrottlingC is { } thr && thr > 0)
        {
            if (t >= thr)
            {
                active = true;
                evidence.Add($"APU Tctl {FormatC(t)} >= governor throttle threshold {thr}°C.");
            }
            else
            {
                evidence.Add($"APU Tctl {FormatC(t)} is below governor throttle threshold ({thr}°C).");
            }
        }

        foreach (var vrm in sensors.Where(s => s.Available && s.Source == "bc250_vrm" && s.Category == "Temperature"))
        {
            if (vrm.NumericValue is >= 100.0)
            {
                active = true;
                evidence.Add($"{vrm.Name} is elevated at {vrm.DisplayValue} (limit 125°C).");
            }
        }

        if (cpu.ThrottleEvents is > 0)
        {
            active = true;
            evidence.Add($"CPU kernel thermal_throttle counters recorded {cpu.ThrottleEvents} event(s).");
        }
        else if (cpu.ThrottleEvents == 0)
        {
            evidence.Add("CPU kernel thermal_throttle counters: 0 events.");
        }

        if (cpu.BiosLimitMHz is { } bl && cpu.LimitMaxMHz is { } lm && bl < lm)
        {
            active = true;
            evidence.Add($"CPU BIOS frequency limit ({bl} MHz) is below configured max ({lm} MHz).");
        }

        if (gpu.CardName is not null)
        {
            var ttl = ReadTrim(Path.Combine(e.SysRoot, "class", "drm", gpu.CardName, "device", "thermal_throttling_logging"));
            if (!string.IsNullOrEmpty(ttl))
                evidence.Add("Kernel GPU thermal logging: " + ttl);
        }

        if (evidence.Count == 0)
            return new ThrottlingSummary("Unavailable", false, ["No readable thermal/throttle counters exposed."]);
        return new ThrottlingSummary(active ? "Throttling evidence detected" : "None observed", active, evidence);
    }

    private static SystemCapabilities ProbeCapabilities(
        HardwareProbeEnvironment e,
        CpuTelemetry cpu,
        MemoryTelemetry mem,
        GovernorStatus governor)
    {
        var kernel = ReadTrim(Path.Combine(e.ProcRoot, "sys", "kernel", "osrelease")) ?? Environment.OSVersion.VersionString;
        var amdgpuParams = new Dictionary<string, string>(StringComparer.Ordinal);
        var paramDir = Path.Combine(e.SysRoot, "module", "amdgpu", "parameters");
        foreach (var name in new[] { "bc250_vm_flush", "cwsr_enable", "sched_policy", "vm_update_mode", "bc250_gfx_queues", "bc250_tlb_flush_type" })
        {
            if (ReadTrim(Path.Combine(paramDir, name)) is { Length: > 0 } val)
                amdgpuParams[name] = val;
        }
        if (ReadTrim(Path.Combine(e.SysRoot, "module", "ttm", "parameters", "pages_limit")) is { Length: > 0 } ttmPages)
            amdgpuParams["ttm.pages_limit"] = ttmPages;

        int? activeCus = null;
        string? gfxTarget = null;
        var kfdNodes = Path.Combine(e.SysRoot, "class", "kfd", "kfd", "topology", "nodes");
        if (Directory.Exists(kfdNodes))
        {
            foreach (var node in Directory.EnumerateDirectories(kfdNodes))
            {
                var propsText = ReadAllTextSafe(Path.Combine(node, "properties"));
                if (propsText is null) continue;
                int simds = 0, perCu = 0;
                string? target = null;
                foreach (var line in propsText.Split('\n'))
                {
                    var parts = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
                    if (parts.Length < 2) continue;
                    if (parts[0] == "simd_count") int.TryParse(parts[1], out simds);
                    else if (parts[0] == "simd_per_cu") int.TryParse(parts[1], out perCu);
                    else if (parts[0] == "gfx_target_version") target = parts[1];
                }
                if (simds > 0 && perCu > 0)
                {
                    activeCus = simds / perCu;
                    gfxTarget = target;
                    break;
                }
            }
        }

        // Mesa / Vulkan version (best effort, never blocks)
        var mesa = "Unavailable";
        var vkSummary = "Unavailable";
        var vk = e.Runner("vulkaninfo", ["--summary"], 2500);
        if (vk.ExitCode == 0 && !string.IsNullOrWhiteSpace(vk.StdOut))
        {
            var mDriver = Regex.Match(vk.StdOut, @"driverInfo\s*=\s*(.+)");
            if (mDriver.Success) mesa = mDriver.Groups[1].Value.Trim();
            var mApi = Regex.Match(vk.StdOut, @"Vulkan Instance Version:\s*(.+)");
            if (mApi.Success) vkSummary = "Vulkan " + mApi.Groups[1].Value.Trim();
        }
        if (mesa == "Unavailable")
        {
            var pac = e.Runner("pacman", ["-Q", "mesa"], 1500);
            if (pac.ExitCode == 0 && !string.IsNullOrWhiteSpace(pac.StdOut))
                mesa = pac.StdOut.Trim();
        }

        // MastaG bc250-fixes 1-6 read-only doctor checks
        var findings = new List<DoctorFinding>();

        var minTtlPath = Path.Combine(e.SysRoot, "kernel", "mm", "lru_gen", "min_ttl_ms");
        var minTtl = ReadTrim(minTtlPath);
        if (minTtl is not null)
        {
            var ok = minTtl == "0";
            findings.Add(new("mglru_min_ttl_ms", "MGLRU min_ttl_ms (bc250-fixes)", ok ? "ok" : "warn", minTtl,
                ok ? "Matches upstream recommendation (0 ms) to prevent premature kswapd OOM kills on 16 GiB BC-250."
                   : $"Value is {minTtl} ms (CachyOS default 100 ms can trigger premature OOM kills). Recommended: 0 via tmpfiles.d/bc250-fixes."));
        }
        else
        {
            findings.Add(new("mglru_min_ttl_ms", "MGLRU min_ttl_ms", "info", "Unavailable",
                "MGLRU sysfs node not present on this kernel."));
        }

        var compactPath = Path.Combine(e.ProcRoot, "sys", "vm", "compact_unevictable_allowed");
        var compact = ReadTrim(compactPath);
        if (compact is not null)
        {
            var ok = compact == "0";
            findings.Add(new("compact_unevictable_allowed", "vm.compact_unevictable_allowed (bc250-fixes)", ok ? "ok" : "warn", compact,
                ok ? "Locked external GPU userptr ranges (mlock2) are protected from compaction-induced KFD queue eviction."
                   : "Value is 1; kernel compaction can migrate mlock2 GPU ranges and stall KFD queues. Recommended: 0 via sysctl."));
        }
        else
        {
            findings.Add(new("compact_unevictable_allowed", "vm.compact_unevictable_allowed", "unavailable", "Unavailable",
                "Sysctl path unreadable."));
        }

        var memlock = ReadMemlockLimit(Path.Combine(e.ProcRoot, "self", "limits"));
        if (memlock is not null)
        {
            var ok = memlock.Value.Unlimited || memlock.Value.HardBytes >= 64L * 1024 * 1024;
            var label = memlock.Value.Unlimited ? "unlimited" : $"{memlock.Value.SoftBytes / (1024 * 1024)} MiB / {memlock.Value.HardBytes / (1024 * 1024)} MiB";
            findings.Add(new("rlimit_memlock", "RLIMIT_MEMLOCK (external GPU mlock2)", ok ? "ok" : "warn", label,
                ok ? "Sufficient locked-memory budget for external GPU ranges."
                   : "Hard RLIMIT_MEMLOCK is below 64 MiB; mlock2 external ranges may fall back unlocked."));
        }

        findings.Add(new("cpu_topology", "BC-250 CPU topology", "ok", cpu.VariantLabel,
            cpu.LogicalCpus < 16
                ? "Non-16T BC-250 detected; KytyPS5 HostCpus guard automatically keeps title affinity masks safe across available cores."
                : "16-thread host detected; full PS5 affinity layout supported."));

        findings.Add(new("governor_daemon", "cyan-skillfish-governor D-Bus", governor.Available ? "ok" : "info",
            governor.Source,
            governor.Available
                ? $"Reachable (Allowed {governor.AllowedMinMHz}–{governor.AllowedMaxMHz} MHz, Current {governor.CurrentMinMHz}–{governor.CurrentMaxMHz} MHz)."
                : (governor.Note ?? "Not running or D-Bus inaccessible; read-only sysfs fallback active.")));

        findings.Add(new("zswap_policy", "zswap & shrinker", mem.ZswapEnabled == "Y" ? "ok" : "info",
            $"enabled={mem.ZswapEnabled}, shrinker={mem.ZswapShrinker}, comp={mem.ZswapCompressor}",
            "Per-game zswap shrinker policy is managed cleanly via KytyPS5 Auto/Enabled/Disabled settings."));

        return new SystemCapabilities(kernel, mesa, vkSummary, activeCus, gfxTarget, amdgpuParams, findings);
    }

    // ---- D-Bus & sysfs helpers ----

    private static string? GetDbusProperty(HardwareProbeEnvironment e, string path, string iface, string prop)
    {
        var r = e.Runner("busctl", ["--system", "get-property", GovernorService, path, iface, prop], 1500);
        if (r.ExitCode == 0 && !string.IsNullOrWhiteSpace(r.StdOut))
            return r.StdOut.Trim();
        var ds = e.Runner("dbus-send", ["--system", "--print-reply", $"--dest={GovernorService}", path,
            "org.freedesktop.DBus.Properties.Get", $"string:{iface}", $"string:{prop}"], 1500);
        return ds.ExitCode == 0 ? ds.StdOut.Trim() : null;
    }

    private static (int ExitCode, string StdOut, string StdErr) CallDbusSetProperty(
        HardwareProbeEnvironment e, string path, string iface, string prop, string sig, string val)
    {
        var r = e.Runner("busctl", ["--system", "set-property", GovernorService, path, iface, prop, sig, val], 2000);
        if (r.ExitCode == 0) return r;
        var dbusType = sig == "b" ? "boolean" : "uint32";
        return e.Runner("dbus-send", ["--system", "--print-reply", $"--dest={GovernorService}", path,
            "org.freedesktop.DBus.Properties.Set", $"string:{iface}", $"string:{prop}", $"variant:{dbusType}:{val}"], 2000);
    }

    private static (int ExitCode, string StdOut, string StdErr) CallDbusMethod(
        HardwareProbeEnvironment e, string path, string iface, string method, string sig, params string[] values)
    {
        var args = new List<string> { "--system", "call", GovernorService, path, iface, method, sig };
        args.AddRange(values);
        var r = e.Runner("busctl", args, 2000);
        if (r.ExitCode == 0) return r;
        var dsArgs = new List<string> { "--system", "--print-reply", $"--dest={GovernorService}", path, $"{iface}.{method}" };
        for (var i = 0; i < values.Length; i++)
        {
            var t = i < sig.Length && sig[i] == 'd' ? "double" : "uint32";
            dsArgs.Add($"{t}:{values[i]}");
        }
        return e.Runner("dbus-send", dsArgs, 2000);
    }

    private static bool? ParseDbusBool(string? raw)
    {
        if (string.IsNullOrWhiteSpace(raw)) return null;
        if (Regex.IsMatch(raw, @"\btrue\b", RegexOptions.IgnoreCase)) return true;
        if (Regex.IsMatch(raw, @"\bfalse\b", RegexOptions.IgnoreCase)) return false;
        return null;
    }

    private static int? ParseDbusInt(string? raw)
    {
        if (string.IsNullOrWhiteSpace(raw)) return null;
        var m = Regex.Match(raw, @"(-?\d+)\s*$");
        return m.Success && int.TryParse(m.Groups[1].Value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var v) ? v : null;
    }

    private static double? ParseDbusDouble(string? raw)
    {
        if (string.IsNullOrWhiteSpace(raw)) return null;
        var m = Regex.Match(raw, @"(-?\d+(?:\.\d+)?)\s*$");
        return m.Success && double.TryParse(m.Groups[1].Value, NumberStyles.Float, CultureInfo.InvariantCulture, out var v) ? v : null;
    }

    private static bool? CheckGovernorFixFreq(HardwareProbeEnvironment e)
    {
        foreach (var cfgRel in new[] { "cyan-skillfish-governor-smu/config.toml", "cyan-skillfish-governor/config.toml" })
        {
            var text = ReadAllTextSafe(Path.Combine(e.EtcRoot, cfgRel));
            if (text is null) continue;
            var (_, _, _, _, fixFreq) = ParseGovernorConfig(text);
            if (fixFreq is not null) return fixFreq;
        }
        return null;
    }

    private static (int? Min, int? Max, int? Thr, int? Rec, bool? FixFreq) ParseGovernorConfig(string toml)
    {
        string section = "";
        int? min = null, max = null, thr = null, rec = null;
        bool? fixFreq = null;
        foreach (var rawLine in toml.Split('\n'))
        {
            var line = rawLine.Split('#')[0].Trim();
            if (line.Length == 0) continue;
            if (line.StartsWith('[') && line.EndsWith(']')) { section = line; continue; }
            var eq = line.IndexOf('=');
            if (eq <= 0) continue;
            var k = line[..eq].Trim();
            var v = line[(eq + 1)..].Trim().Replace("_", "");
            if (section == "[frequency-range]" && k == "min" && int.TryParse(v, out var mn)) min = mn;
            else if (section == "[frequency-range]" && k == "max" && int.TryParse(v, out var mx)) max = mx;
            else if (section == "[temperature]" && k == "throttling" && int.TryParse(v, out var th)) thr = th;
            else if (section == "[temperature]" && k == "throttling_recovery" && int.TryParse(v, out var rc)) rec = rc;
            else if (section == "[gpu-usage]" && k == "fix-freq")
            {
                if (v == "true") fixFreq = true;
                else if (v == "false") fixFreq = false;
            }
        }
        return (min, max, thr, rec, fixFreq);
    }

    private static bool AddVrmVolt(string dir, string prefix, string fallback, List<SensorReading> list)
    {
        if (ReadLong(Path.Combine(dir, prefix + "_input")) is not { } mv || mv <= 0 || mv > 20_000) return false;
        var label = ReadTrim(Path.Combine(dir, prefix + "_label")) ?? fallback;
        var display = mv >= 2000
            ? string.Format(CultureInfo.InvariantCulture, "{0:0.00} V", mv / 1000.0)
            : $"{mv} mV";
        list.Add(new("Voltage", label, "bc250_vrm", display, mv, "mV", true));
        return true;
    }

    private static void AddVrmCurr(string dir, string prefix, string fallback, List<SensorReading> list)
    {
        if (ReadLong(Path.Combine(dir, prefix + "_input")) is not { } ma || ma < 0 || ma > 300_000) return;
        var label = ReadTrim(Path.Combine(dir, prefix + "_label")) ?? fallback;
        var a = ma / 1000.0;
        list.Add(new("Current", label, "bc250_vrm", string.Format(CultureInfo.InvariantCulture, "{0:0.0} A", a), a, "A", true));
    }

    private static bool AddVrmPower(string dir, string prefix, string fallback, List<SensorReading> list)
    {
        if (ReadLong(Path.Combine(dir, prefix + "_input")) is not { } uw || uw < 0 || uw > 300_000_000) return false;
        var label = ReadTrim(Path.Combine(dir, prefix + "_label")) ?? fallback;
        var w = uw / 1_000_000.0;
        list.Add(new("Power", label, "bc250_vrm", FormatW(w), w, "W", true));
        return true;
    }

    private static bool AddVrmTemp(string dir, string prefix, string fallback, List<SensorReading> list)
    {
        if (ReadLong(Path.Combine(dir, prefix + "_input")) is not { } mc || mc <= 0 || mc > 150_000) return false;
        var label = ReadTrim(Path.Combine(dir, prefix + "_label")) ?? fallback;
        var c = mc / 1000.0;
        list.Add(new("Temperature", label, "bc250_vrm", FormatC(c), c, "°C", true));
        return true;
    }

    private static (bool Unlimited, long SoftBytes, long HardBytes)? ReadMemlockLimit(string limitsPath)
    {
        var text = ReadAllTextSafe(limitsPath);
        if (text is null) return null;
        foreach (var line in text.Split('\n'))
        {
            if (!line.StartsWith("Max locked memory", StringComparison.Ordinal)) continue;
            var rest = line["Max locked memory".Length..].Trim();
            var parts = rest.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length < 2) return null;
            if (parts[0] == "unlimited" || parts[1] == "unlimited") return (true, long.MaxValue, long.MaxValue);
            if (long.TryParse(parts[0], out var soft) && long.TryParse(parts[1], out var hard))
                return (false, soft, hard);
        }
        return null;
    }

    private static bool IsFileWritableByCurrentUser(string path)
    {
        if (!File.Exists(path)) return false;
        try
        {
            using var _ = File.Open(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite);
            return true;
        }
        catch { return false; }
    }

    private static long ParseMemInfoKb(string line)
    {
        var m = Regex.Match(line, @"(\d+)");
        return m.Success && long.TryParse(m.Groups[1].Value, out var kb) ? kb : 0;
    }

    private static string? ReadTrim(string path)
    {
        try { return File.Exists(path) ? File.ReadAllText(path).Trim() : null; }
        catch { return null; }
    }

    private static string? ReadAllTextSafe(string path)
    {
        try { return File.Exists(path) ? File.ReadAllText(path) : null; }
        catch { return null; }
    }

    private static int? ReadInt(string path) =>
        ReadTrim(path) is { } s && int.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out var v) ? v : null;

    private static long? ReadLong(string path) =>
        ReadTrim(path) is { } s && long.TryParse(s, NumberStyles.Integer, CultureInfo.InvariantCulture, out var v) ? v : null;

    private static string FormatC(double c) => string.Format(CultureInfo.InvariantCulture, "{0:0.0} °C", c);
    private static string FormatW(double w) => string.Format(CultureInfo.InvariantCulture, "{0:0.0} W", w);

    public static (int ExitCode, string StdOut, string StdErr) RunProcess(string exe, IReadOnlyList<string> args, int timeoutMs)
    {
        try
        {
            var psi = new ProcessStartInfo(exe)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
            };
            foreach (var a in args) psi.ArgumentList.Add(a);
            using var p = Process.Start(psi);
            if (p is null) return (-1, "", "Failed to start " + exe);
            var outTask = p.StandardOutput.ReadToEndAsync();
            var errTask = p.StandardError.ReadToEndAsync();
            if (!p.WaitForExit(timeoutMs))
            {
                try { p.Kill(entireProcessTree: true); } catch { }
                return (-2, "", "Timed out");
            }
            return (p.ExitCode, outTask.GetAwaiter().GetResult(), errTask.GetAwaiter().GetResult());
        }
        catch (Exception ex)
        {
            return (-1, "", ex.Message);
        }
    }
}
