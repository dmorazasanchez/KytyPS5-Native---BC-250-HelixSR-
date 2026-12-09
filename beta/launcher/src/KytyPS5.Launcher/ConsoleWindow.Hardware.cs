using System.Globalization;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private HardwareSnapshot? _hardwareSnapshot;
    private bool _hardwareLoading;

    private void RefreshHardwarePage(string? focusName = null)
    {
        if (_closing || _page != "settings" || _groups[_category].Id != "Hardware") return;
        SetCategory(_category);
        var target = focusName is not null ? _rows.FirstOrDefault(r => Equals(r.Name, focusName)) : null;
        Focus(target ?? _rows.FirstOrDefault());
    }

    private async void RefreshHardwareSnapshotAsync(string? focusName = null)
    {
        if (_hardwareLoading || _closing) return;
        _hardwareLoading = true;
        try
        {
            var snap = await Task.Run(() => HardwareCentre.Probe());
            if (_closing) return;
            _hardwareSnapshot = snap;
            if (_page == "settings" && _groups[_category].Id == "Hardware" && _modal is null)
                RefreshHardwarePage(focusName);
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine("[HardwareCentre] Probe failed: " + ex.Message);
        }
        finally
        {
            _hardwareLoading = false;
        }
    }

    private void AddHardwareSettings(StackPanel content)
    {
        if (_hardwareSnapshot is null && !_hardwareLoading &&
            Environment.GetEnvironmentVariable("KYTYPS5_UI_SMOKE_DIR") is null &&
            Environment.GetEnvironmentVariable("KYTYPS5_POINTER_TEST_DIR") is null)
            RefreshHardwareSnapshotAsync();

        var snap = _hardwareSnapshot;

        // ---- Live overview & sensor summary card ----
        content.Children.Add(BuildHardwareSummaryCard(snap));

        // ---- Actions ----
        AddUpdatesSectionHeading(content, "TELEMETRY & DIAGNOSTICS");

        var refreshRow = Setting(
            "Refresh live sensors & governor state",
            snap is null ? "Probing…" : "Refresh now",
            snap is null
                ? "Reading sysfs clocks, hwmon sensors, memory, capabilities, and cyan-skillfish-governor D-Bus."
                : $"Last sampled {snap.CapturedAt} (read-only probe; no clocks or policies modified).");
        refreshRow.Name = "HwRefresh";
        refreshRow.Click += (_, _) =>
        {
            _hardwareSnapshot = null;
            RefreshHardwareSnapshotAsync("HwRefresh");
            _saveStatus.Text = "↻  Refreshing live hardware telemetry…";
        };
        content.Children.Add(refreshRow);

        var sensorRow = Setting(
            "Inspect all sensors, throttling & capabilities",
            snap is null ? "…" : $"{snap.Sensors.Count(s => s.Available)} live / {snap.Sensors.Count(s => !s.Available)} N/A",
            "Shows every temperature, voltage, current, power, fan RPM, throttling check, and bc250-fixes doctor status.");
        sensorRow.Name = "HwDetails";
        sensorRow.Click += (_, _) => ShowHardwareDetailsModal();
        content.Children.Add(sensorRow);

        // ---- Section: Governor (cyan-skillfish-governor D-Bus) ----
        AddUpdatesSectionHeading(content, "GPU GOVERNOR (CYAN-SKILLFISH-GOVERNOR D-BUS)");

        var gov = snap?.Governor;
        var unlockValue = _preferences.Hardware.AllowGovernorControl ? "Unlocked (Bounded)" : "Read-only (Default)";
        var unlockRow = Setting(
            "Governor write controls",
            unlockValue,
            "Read-only by default. Opting in enables bounded clock range, performance mode, and thermal threshold controls strictly inside governor Allowed limits. No voltage, OC, firmware, or sudo changes.");
        unlockRow.Name = "HwGovUnlock";
        void ToggleGovernorUnlock(int _)
        {
            if (_preferences.Hardware.AllowGovernorControl)
            {
                _preferences.Hardware.AllowGovernorControl = false;
                _preferences.Save();
                _saveStatus.Text = "✓  Hardware Centre returned to Read-only mode.";
                RefreshHardwarePage("HwGovUnlock");
                return;
            }
            Confirm(
                "Unlock bounded governor controls?",
                "This enables user-confirmed GPU frequency range and Performance Mode changes via the documented unprivileged com.cyanskillfish.Governor D-Bus API.\n\n" +
                "• Strictly clamped within governor Allowed bounds (no automatic OC, voltage, or firmware changes).\n" +
                "• Your current governor settings are snapshotted before any write so you can restore Previous or Initial defaults anytime.",
                "Unlock bounded controls",
                () =>
                {
                    _preferences.Hardware.AllowGovernorControl = true;
                    _preferences.Save();
                    _saveStatus.Text = "✓  Bounded governor controls unlocked.";
                    RefreshHardwarePage("HwGovUnlock");
                });
        }
        unlockRow.Click += (_, _) => ToggleGovernorUnlock(1);
        _adjust[unlockRow] = ToggleGovernorUnlock;
        content.Children.Add(unlockRow);

        if (_preferences.Hardware.AllowGovernorControl && gov is { Available: true, CanControl: true })
        {
            var perfOn = gov.PerformanceModeEnabled == true;
            var perfRow = Setting(
                "Governor Performance Mode",
                perfOn ? "On" : "Off",
                $"Allowed: {gov.AllowedMinMHz}–{gov.AllowedMaxMHz} MHz  ·  Initial: {gov.InitialMinMHz}–{gov.InitialMaxMHz} MHz  ·  Current: {gov.CurrentMinMHz}–{gov.CurrentMaxMHz} MHz");
            perfRow.Name = "HwGovPerf";
            void FlipPerf(int _)
            {
                var target = !perfOn;
                var res = HardwareCentre.SetPerformanceMode(true, target);
                _saveStatus.Text = (res.Ok ? "✓  " : "⚠  ") + res.Message;
                if (!res.Ok) Message("Governor update failed", res.Message);
                RefreshHardwareSnapshotAsync("HwGovPerf");
            }
            perfRow.Click += (_, _) => FlipPerf(1);
            _adjust[perfRow] = FlipPerf;
            content.Children.Add(perfRow);

            var curMin = gov.CurrentMinMHz ?? gov.InitialMinMHz ?? gov.AllowedMinMHz ?? 500;
            var curMax = gov.CurrentMaxMHz ?? gov.InitialMaxMHz ?? gov.AllowedMaxMHz ?? 2230;
            var allowMin = gov.AllowedMinMHz ?? 500;
            var allowMax = gov.AllowedMaxMHz ?? 2230;

            var minRow = Setting(
                "Requested GPU min clock (Current)",
                $"{curMin} MHz",
                $"Adjust in 50 MHz steps inside Allowed bounds ({allowMin}–{curMax} MHz). Initial startup default: {gov.InitialMinMHz} MHz.");
            minRow.Name = "HwGovMin";
            void StepMin(int dir)
            {
                var next = Math.Clamp(curMin + dir * 50, allowMin, curMax);
                if (next == curMin) return;
                var res = HardwareCentre.ApplyGovernorRange(true, next, curMax);
                _saveStatus.Text = (res.Ok ? "✓  " : "⚠  ") + res.Message;
                if (!res.Ok) Message("Governor range rejected", res.Message);
                RefreshHardwareSnapshotAsync("HwGovMin");
            }
            minRow.Click += (_, _) => StepMin(1);
            _adjust[minRow] = StepMin;
            content.Children.Add(minRow);

            var maxRow = Setting(
                "Requested GPU max clock (Current)",
                $"{curMax} MHz",
                $"Adjust in 50 MHz steps inside Allowed bounds ({curMin}–{allowMax} MHz). Initial startup default: {gov.InitialMaxMHz} MHz.");
            maxRow.Name = "HwGovMax";
            void StepMax(int dir)
            {
                var next = Math.Clamp(curMax + dir * 50, curMin, allowMax);
                if (next == curMax) return;
                var res = HardwareCentre.ApplyGovernorRange(true, curMin, next);
                _saveStatus.Text = (res.Ok ? "✓  " : "⚠  ") + res.Message;
                if (!res.Ok) Message("Governor range rejected", res.Message);
                RefreshHardwareSnapshotAsync("HwGovMax");
            }
            maxRow.Click += (_, _) => StepMax(-1);
            _adjust[maxRow] = StepMax;
            content.Children.Add(maxRow);

            var prevSnap = HardwareCentre.LoadPreviousGovernorSnapshot();
            var restorePrevRow = Setting(
                "Restore previous governor settings",
                prevSnap is not null ? $"{prevSnap.MinMHz}–{prevSnap.MaxMHz} MHz" : "No snapshot yet",
                "Restores the exact governor range, performance mode, and thermal thresholds captured before your first edit.");
            restorePrevRow.Name = "HwGovRestorePrev";
            restorePrevRow.Click += (_, _) =>
            {
                var res = HardwareCentre.RestoreGovernorPrevious(true);
                _saveStatus.Text = (res.Ok ? "✓  " : "⚠  ") + res.Message;
                if (!res.Ok) Message("Restore previous", res.Message);
                RefreshHardwareSnapshotAsync("HwGovRestorePrev");
            };
            content.Children.Add(restorePrevRow);

            var restoreInitRow = Setting(
                "Restore governor Initial defaults",
                $"{gov.InitialMinMHz}–{gov.InitialMaxMHz} MHz",
                "Restores startup config.toml Initial range and turns Performance Mode Off.");
            restoreInitRow.Name = "HwGovRestoreInit";
            restoreInitRow.Click += (_, _) => Confirm(
                "Restore governor Initial defaults?",
                $"Reset Current GPU range to Initial startup defaults ({gov.InitialMinMHz}–{gov.InitialMaxMHz} MHz) and disable Performance Mode?",
                "Restore defaults",
                () =>
                {
                    var res = HardwareCentre.RestoreGovernorInitial(true);
                    _saveStatus.Text = (res.Ok ? "✓  " : "⚠  ") + res.Message;
                    if (!res.Ok) Message("Restore defaults failed", res.Message);
                    RefreshHardwareSnapshotAsync("HwGovRestoreInit");
                });
            content.Children.Add(restoreInitRow);
        }
        else if (_preferences.Hardware.AllowGovernorControl)
        {
            var unavailRow = Setting(
                "Governor D-Bus status",
                gov?.Source ?? "Unavailable",
                gov?.Note ?? "cyan-skillfish-governor D-Bus service is unreachable; falling back to read-only telemetry.");
            unavailRow.Name = "HwGovStatus";
            unavailRow.Click += (_, _) => ShowHardwareDetailsModal();
            content.Children.Add(unavailRow);
        }

        // ---- Section: Opt-in Performance Overlay Telemetry ----
        AddUpdatesSectionHeading(content, "IN-GAME OVERLAY & TELEMETRY (OPT-IN)");

        var teleRow = Setting(
            "Low-overhead session telemetry CSV log",
            _preferences.Hardware.TelemetryLogEnabled ? "On" : "Off",
            "Opt-in local 1 Hz telemetry log (rendered/displayed FPS, p50/p95/p99, clocks, VRAM/GTT/RAM, waits) written only under your local state logs folder. Never uploaded.");
        teleRow.Name = "HwTelemetryLog";
        void ToggleTelemetry(int _)
        {
            _preferences.Hardware.TelemetryLogEnabled = !_preferences.Hardware.TelemetryLogEnabled;
            _preferences.Save();
            UpdateRowValue(teleRow, _preferences.Hardware.TelemetryLogEnabled ? "On" : "Off");
            _saveStatus.Text = "✓  Telemetry preference saved (applies on next launch).";
        }
        teleRow.Click += (_, _) => ToggleTelemetry(1);
        _adjust[teleRow] = ToggleTelemetry;
        content.Children.Add(teleRow);

        var fgTimeRow = Setting(
            "Measure FrameGen Vulkan GPU timestamps",
            _preferences.Hardware.FrameGenGpuTiming ? "On" : "Off",
            "Opt-in Vulkan timestamp queries inside FSR 3 Frame Generation (KYTY_FRAMEGEN_TIMING=1) so the overlay can report real measured FG GPU ms.");
        fgTimeRow.Name = "HwFgGpuTiming";
        void ToggleFgTiming(int _)
        {
            _preferences.Hardware.FrameGenGpuTiming = !_preferences.Hardware.FrameGenGpuTiming;
            _preferences.Save();
            UpdateRowValue(fgTimeRow, _preferences.Hardware.FrameGenGpuTiming ? "On" : "Off");
            _saveStatus.Text = "✓  FrameGen GPU timing preference saved (applies on next launch).";
        }
        fgTimeRow.Click += (_, _) => ToggleFgTiming(1);
        _adjust[fgTimeRow] = ToggleFgTiming;
        content.Children.Add(fgTimeRow);
    }

    private static Border BuildHardwareSummaryCard(HardwareSnapshot? snap)
    {
        var box = new StackPanel { Spacing = 7 };
        if (snap is null)
        {
            box.Children.Add(Text("Probing BC-250 clocks, hwmon sensors, memory, and governor D-Bus…", 17, "#BED9F4"));
        }
        else
        {
            var cpuActual = snap.Cpu.ActualAvgMHz is { } ca ? $"{ca} MHz avg ({snap.Cpu.ActualMinMHz}–{snap.Cpu.ActualMaxMHz})" : "Unavailable";
            var cpuLimits = snap.Cpu.LimitMinMHz is { } clMin && snap.Cpu.LimitMaxMHz is { } clMax
                ? $"{clMin}–{clMax} MHz ({snap.Cpu.Governor ?? "?"})" : "Unavailable";
            box.Children.Add(Text($"CPU  {snap.Cpu.VariantLabel}   ·   Actual: {cpuActual}   ·   Limits: {cpuLimits}", 17, "#F5F6FA", FontWeight.SemiBold));

            var gpuActual = snap.Gpu.ActualClockReliable && snap.Gpu.ActualClockMHz is { } ga
                ? $"{ga} MHz"
                : "Unavailable (raw SMU metric unreliable)";
            var govLine = snap.Governor.Available
                ? $"Current: {snap.Governor.CurrentMinMHz}–{snap.Governor.CurrentMaxMHz} MHz  |  Initial: {snap.Governor.InitialMinMHz}–{snap.Governor.InitialMaxMHz}  |  Allowed: {snap.Governor.AllowedMinMHz}–{snap.Governor.AllowedMaxMHz}  |  Perf: {(snap.Governor.PerformanceModeEnabled == true ? "On" : "Off")}"
                : $"Governor: {snap.Governor.Source}" + (snap.Governor.AllowedMinMHz is not null ? $" (Config {snap.Governor.AllowedMinMHz}–{snap.Governor.AllowedMaxMHz} MHz)" : "");
            box.Children.Add(Text($"GPU  {snap.Gpu.PciDeviceId ?? "?"} ({snap.Capabilities.ComputeUnits?.ToString(CultureInfo.InvariantCulture) ?? "?"} CU)   ·   Actual clock: {gpuActual}", 16, "#C9E6FF"));
            box.Children.Add(Text(govLine, 15, snap.Governor.Available ? "#8AF0B8" : "#FFD27D"));

            var apuTemp = snap.Sensors.FirstOrDefault(s => s.Available && s.Source == "k10temp")?.DisplayValue ?? "Unavailable";
            var gpuV = snap.Sensors.FirstOrDefault(s => s.Available && s.Name.Contains("GPU", StringComparison.OrdinalIgnoreCase) && s.Category == "Voltage")?.DisplayValue ?? "Unavailable";
            var gpuW = snap.Sensors.FirstOrDefault(s => s.Available && s.Name.Contains("GPU", StringComparison.OrdinalIgnoreCase) && s.Category == "Power")?.DisplayValue ?? "Unavailable";
            var fanText = snap.Fans.Count > 0
                ? string.Join(", ", snap.Fans.Select(f => $"{f.Name}: {f.Rpm} RPM ({f.Mode})"))
                : "No active RPM sensor";
            box.Children.Add(Text($"Sensors  APU: {apuTemp}   ·   GPU: {gpuV} / {gpuW}   ·   Fans: {fanText}", 15, "#D6E3F3"));

            var ramUsed = Math.Max(0, snap.Memory.RamTotalBytes - snap.Memory.RamAvailableBytes);
            box.Children.Add(Text(
                $"Memory  RAM {UpdateService.FormatSize(ramUsed)}/{UpdateService.FormatSize(snap.Memory.RamTotalBytes)}  ·  " +
                $"VRAM {UpdateService.FormatSize(snap.Memory.VramUsedBytes)}/{UpdateService.FormatSize(snap.Memory.VramTotalBytes)}  ·  " +
                $"GTT {UpdateService.FormatSize(snap.Memory.GttUsedBytes)}/{UpdateService.FormatSize(snap.Memory.GttTotalBytes)}  ·  " +
                $"zswap={snap.Memory.ZswapEnabled} (shrinker={snap.Memory.ZswapShrinker})",
                14, "#A7B9CE"));

            var warns = snap.Capabilities.Findings.Count(f => f.Status == "warn");
            var thrColor = snap.Throttling.Active ? "#FF8B8B" : (warns > 0 ? "#FFD27D" : "#8AF0B8");
            box.Children.Add(Text(
                $"Throttling: {snap.Throttling.Status}   ·   Kernel: {snap.Capabilities.KernelRelease}   ·   Mesa: {snap.Capabilities.MesaVersion}   ·   Doctor warnings: {warns}",
                14, thrColor));
        }

        return new Border
        {
            Background = Brush("#132336"),
            BorderBrush = Brush("#294566"),
            BorderThickness = new(1),
            CornerRadius = new(10),
            Padding = new(20, 16),
            Margin = new(0, 0, 0, 8),
            Child = box,
        };
    }

    private void ShowHardwareDetailsModal()
    {
        var snap = _hardwareSnapshot ?? HardwareCentre.Probe();
        _hardwareSnapshot = snap;
        var lines = new List<string>
        {
            $"Sampled: {snap.CapturedAt}",
            $"Kernel: {snap.Capabilities.KernelRelease}  |  Mesa: {snap.Capabilities.MesaVersion}  |  {snap.Capabilities.VulkanSummary}",
            $"CPU: {snap.Cpu.VariantLabel}  |  Driver: {snap.Cpu.Driver ?? "Unavailable"}  |  Governor: {snap.Cpu.Governor ?? "Unavailable"}",
            $"  Actual: {(snap.Cpu.ActualAvgMHz is not null ? $"{snap.Cpu.ActualAvgMHz} MHz avg ({snap.Cpu.ActualMinMHz}–{snap.Cpu.ActualMaxMHz} MHz)" : "Unavailable")}",
            $"  Requested limits: {(snap.Cpu.LimitMinMHz is not null ? $"{snap.Cpu.LimitMinMHz}–{snap.Cpu.LimitMaxMHz} MHz" : "Unavailable")}" +
                (snap.Cpu.BiosLimitMHz is not null ? $"  |  BIOS limit: {snap.Cpu.BiosLimitMHz} MHz" : ""),
            "",
            $"GPU: {snap.Gpu.CardName ?? "Unavailable"} ({snap.Gpu.PciDeviceId ?? "?"})  |  VBIOS: {snap.Gpu.VbiosVersion ?? "Unavailable"}  |  CUs: {snap.Capabilities.ComputeUnits?.ToString(CultureInfo.InvariantCulture) ?? "Unavailable"}",
            $"  Actual clock: {(snap.Gpu.ActualClockReliable && snap.Gpu.ActualClockMHz is not null ? $"{snap.Gpu.ActualClockMHz} MHz" : "Unavailable")} — {snap.Gpu.ActualClockNote}",
            $"  Hardware OD range: {(snap.Gpu.OdRangeMinMHz is not null ? $"{snap.Gpu.OdRangeMinMHz}–{snap.Gpu.OdRangeMaxMHz} MHz, {snap.Gpu.OdRangeMinMv}–{snap.Gpu.OdRangeMaxMv} mV" : "Unavailable")}",
            $"  Governor ({snap.Governor.Source}):",
            $"    Allowed : {(snap.Governor.AllowedMinMHz is not null ? $"{snap.Governor.AllowedMinMHz}–{snap.Governor.AllowedMaxMHz} MHz" : "Unavailable")}",
            $"    Initial : {(snap.Governor.InitialMinMHz is not null ? $"{snap.Governor.InitialMinMHz}–{snap.Governor.InitialMaxMHz} MHz" : "Unavailable")}",
            $"    Current : {(snap.Governor.CurrentMinMHz is not null ? $"{snap.Governor.CurrentMinMHz}–{snap.Governor.CurrentMaxMHz} MHz" : "Unavailable")}",
            $"    PerfMode: {(snap.Governor.PerformanceModeEnabled is { } pm ? (pm ? "Enabled" : "Disabled") : "Unavailable")}  |  Throttle/Recovery: {(snap.Governor.TempThrottlingC is not null ? $"{snap.Governor.TempThrottlingC}°C / {snap.Governor.TempRecoveryC}°C" : "Unavailable")}",
            "",
            "--- SENSORS ---",
        };
        foreach (var s in snap.Sensors)
            lines.Add($"  [{s.Category}] {s.Name} ({s.Source}): {s.DisplayValue}" + (s.Note is not null ? $"  — {s.Note}" : ""));

        lines.Add("");
        lines.Add("--- FANS ---");
        if (snap.Fans.Count == 0)
            lines.Add("  No active fan RPM sensors detected.");
        else
            foreach (var f in snap.Fans)
                lines.Add($"  {f.Name} ({f.Source}): {f.Rpm} RPM  |  PWM: {(f.PwmPercent is not null ? f.PwmPercent + "%" : "N/A")}  |  Mode: {f.Mode}  |  Control: {(f.Writable ? "Writable" : "Read-only (firmware/privileged)")}");

        lines.Add("");
        lines.Add($"--- THROTTLING EVIDENCE ({snap.Throttling.Status}) ---");
        foreach (var ev in snap.Throttling.Evidence) lines.Add("  • " + ev);

        lines.Add("");
        lines.Add("--- MEMORY & ZSWAP ---");
        lines.Add($"  RAM: {UpdateService.FormatSize(snap.Memory.RamTotalBytes - snap.Memory.RamAvailableBytes)} used / {UpdateService.FormatSize(snap.Memory.RamTotalBytes)} total ({UpdateService.FormatSize(snap.Memory.RamAvailableBytes)} available)");
        lines.Add($"  Swap: {UpdateService.FormatSize(snap.Memory.SwapTotalBytes - snap.Memory.SwapFreeBytes)} used / {UpdateService.FormatSize(snap.Memory.SwapTotalBytes)} total");
        lines.Add($"  VRAM: {UpdateService.FormatSize(snap.Memory.VramUsedBytes)} / {UpdateService.FormatSize(snap.Memory.VramTotalBytes)}  |  GTT: {UpdateService.FormatSize(snap.Memory.GttUsedBytes)} / {UpdateService.FormatSize(snap.Memory.GttTotalBytes)}");
        lines.Add($"  zswap: enabled={snap.Memory.ZswapEnabled}, shrinker={snap.Memory.ZswapShrinker}, compressor={snap.Memory.ZswapCompressor}, max_pool={snap.Memory.ZswapMaxPoolPercent}%");

        lines.Add("");
        lines.Add("--- BC-250 DOCTOR & CAPABILITY FINDINGS ---");
        foreach (var f in snap.Capabilities.Findings)
            lines.Add($"  [{f.Status.ToUpperInvariant()}] {f.Title}: {f.Value}\n       {f.Recommendation}");

        var stack = BeginModal("Hardware Centre — Full Telemetry & Doctor", "Read-only live snapshot (unsupported or unreliable sensors are explicitly marked Unavailable).");
        var box = new TextBox
        {
            Text = string.Join('\n', lines),
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            FontFamily = FontFamily.Parse("monospace"),
            FontSize = 14,
            Height = 520,
        };
        stack.Children.Add(box);
        ModalButtons(stack,
            ("Back", CloseModal),
            ("Scroll up", () => box.CaretIndex = Math.Max(0, box.CaretIndex - 900)),
            ("Scroll down", () => box.CaretIndex = Math.Min(box.Text?.Length ?? 0, box.CaretIndex + 900)));
        Focus(_modalRows[0][0]);
    }
}
