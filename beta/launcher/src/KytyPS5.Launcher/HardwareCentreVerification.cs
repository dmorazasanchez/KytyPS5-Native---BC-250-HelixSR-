using System.Globalization;

namespace KytyPS5;

internal static class HardwareCentreVerification
{
    public static void Run(string root, Action<bool, string> check)
    {
        var mockRoot = Path.Combine(root, "hw-mock");
        var sys = Path.Combine(mockRoot, "sys");
        var proc = Path.Combine(mockRoot, "proc");
        var etc = Path.Combine(mockRoot, "etc");
        var state = Path.Combine(mockRoot, "state");

        // Build synthetic BC-250 sysfs + proc + etc tree (zero real hardware writes!)
        Directory.CreateDirectory(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq"));
        Directory.CreateDirectory(Path.Combine(sys, "devices/system/cpu/cpu0/thermal_throttle"));
        Directory.CreateDirectory(Path.Combine(sys, "devices/system/cpu/cpu1/cpufreq"));
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/scaling_driver"), "acpi-cpufreq\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/scaling_governor"), "schedutil\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/scaling_cur_freq"), "2400000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/scaling_min_freq"), "800000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/scaling_max_freq"), "3200000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/cpufreq/bios_limit"), "3200000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu0/thermal_throttle/core_throttle_count"), "0\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu1/cpufreq/scaling_cur_freq"), "2600000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu1/cpufreq/scaling_min_freq"), "800000\n");
        File.WriteAllText(Path.Combine(sys, "devices/system/cpu/cpu1/cpufreq/scaling_max_freq"), "3200000\n");

        // Synthetic BC-250 DRM card1 with bogus SMU pp_dpm_sclk (6176 MHz) & freq1_input (2587 MHz)
        var cardDev = Path.Combine(sys, "class/drm/card1/device");
        Directory.CreateDirectory(Path.Combine(cardDev, "hwmon/hwmon1"));
        File.WriteAllText(Path.Combine(cardDev, "vendor"), "0x1002\n");
        File.WriteAllText(Path.Combine(cardDev, "device"), "0x13fe\n");
        File.WriteAllText(Path.Combine(cardDev, "vbios_version"), "113-AMDRBN-003\n");
        File.WriteAllText(Path.Combine(cardDev, "gpu_busy_percent"), "42\n");
        File.WriteAllText(Path.Combine(cardDev, "pp_dpm_sclk"), "0: 350Mhz\n1: 6176Mhz *\n2: 2230Mhz\n");
        File.WriteAllText(Path.Combine(cardDev, "pp_od_clk_voltage"),
            "OD_SCLK:\n0: 6882Mhz *\nOD_RANGE:\nSCLK: 350Mhz 2230Mhz\nVDDC: 700mV 1129mV\n");
        File.WriteAllText(Path.Combine(cardDev, "hwmon/hwmon1/freq1_input"), "2587032704\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_vram_total"), "536870912\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_vram_used"), "268435456\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_vis_vram_total"), "536870912\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_vis_vram_used"), "268435456\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_gtt_total"), "15032385536\n");
        File.WriteAllText(Path.Combine(cardDev, "mem_info_gtt_used"), "2147483648\n");

        // hwmon1 (amdgpu bogus values), hwmon2 (nct6686 fan), hwmon3 (k10temp), hwmon4 (bc250_vrm)
        var hm1 = Path.Combine(sys, "class/hwmon/hwmon1");
        Directory.CreateDirectory(hm1);
        File.WriteAllText(Path.Combine(hm1, "name"), "amdgpu\n");
        File.WriteAllText(Path.Combine(hm1, "temp1_input"), "0\n");
        File.WriteAllText(Path.Combine(hm1, "in0_input"), "42346\n");
        File.WriteAllText(Path.Combine(hm1, "power1_input"), "356649824\n");

        var hm2 = Path.Combine(sys, "class/hwmon/hwmon2");
        Directory.CreateDirectory(hm2);
        File.WriteAllText(Path.Combine(hm2, "name"), "nct6686\n");
        File.WriteAllText(Path.Combine(hm2, "fan1_input"), "0\n");
        File.WriteAllText(Path.Combine(hm2, "fan2_label"), "Pump Fan\n");
        File.WriteAllText(Path.Combine(hm2, "fan2_input"), "2120\n");
        File.WriteAllText(Path.Combine(hm2, "pwm2"), "127\n");
        File.WriteAllText(Path.Combine(hm2, "pwm2_enable"), "2\n");

        var hm3 = Path.Combine(sys, "class/hwmon/hwmon3");
        Directory.CreateDirectory(hm3);
        File.WriteAllText(Path.Combine(hm3, "name"), "k10temp\n");
        File.WriteAllText(Path.Combine(hm3, "temp1_label"), "Tctl\n");
        File.WriteAllText(Path.Combine(hm3, "temp1_input"), "54500\n");

        var hm4 = Path.Combine(sys, "class/hwmon/hwmon4");
        Directory.CreateDirectory(hm4);
        File.WriteAllText(Path.Combine(hm4, "name"), "bc250_vrm\n");
        File.WriteAllText(Path.Combine(hm4, "in2_label"), "GPU Core Voltage\n");
        File.WriteAllText(Path.Combine(hm4, "in2_input"), "850\n");
        File.WriteAllText(Path.Combine(hm4, "power2_label"), "GPU Power\n");
        File.WriteAllText(Path.Combine(hm4, "power2_input"), "65000000\n");
        File.WriteAllText(Path.Combine(hm4, "temp2_label"), "GPU VRM Temp\n");
        File.WriteAllText(Path.Combine(hm4, "temp2_input"), "62000\n");

        // MGLRU + compact_unevictable_allowed + zswap + meminfo + limits + osrelease
        Directory.CreateDirectory(Path.Combine(sys, "kernel/mm/lru_gen"));
        File.WriteAllText(Path.Combine(sys, "kernel/mm/lru_gen/min_ttl_ms"), "100\n");
        Directory.CreateDirectory(Path.Combine(sys, "module/zswap/parameters"));
        File.WriteAllText(Path.Combine(sys, "module/zswap/parameters/enabled"), "Y\n");
        File.WriteAllText(Path.Combine(sys, "module/zswap/parameters/shrinker_enabled"), "N\n");
        File.WriteAllText(Path.Combine(sys, "module/zswap/parameters/compressor"), "lz4\n");
        File.WriteAllText(Path.Combine(sys, "module/zswap/parameters/max_pool_percent"), "25\n");

        Directory.CreateDirectory(Path.Combine(proc, "sys/vm"));
        Directory.CreateDirectory(Path.Combine(proc, "sys/kernel"));
        Directory.CreateDirectory(Path.Combine(proc, "self"));
        File.WriteAllText(Path.Combine(proc, "sys/vm/compact_unevictable_allowed"), "0\n");
        File.WriteAllText(Path.Combine(proc, "sys/kernel/osrelease"), "7.3.8-cachyos-bc250\n");
        File.WriteAllText(Path.Combine(proc, "meminfo"),
            "MemTotal:       16384000 kB\nMemAvailable:   10240000 kB\nSwapTotal:       8192000 kB\nSwapFree:        8000000 kB\n");
        File.WriteAllText(Path.Combine(proc, "self/limits"),
            "Limit                     Soft Limit           Hard Limit           Units\nMax locked memory         67108864             1073741824           bytes\n");

        // Mock in-memory governor D-Bus state (zero real system calls!)
        bool govPerf = false;
        int govCurMin = 500, govCurMax = 2230;
        int govThr = 90, govRec = 85;
        const int govAllowMin = 500, govAllowMax = 2230;
        const int govInitMin = 500, govInitMax = 2230;
        var writeCalls = 0;

        (int, string, string) MockRunner(string exe, IReadOnlyList<string> args, int _)
        {
            if (exe == "busctl" && args.Count >= 5)
            {
                if (args.Contains("NameHasOwner")) return (0, "b true\n", "");
                if (args[1] == "get-property")
                {
                    var path = args[3];
                    var prop = args[5];
                    if (path == HardwareCentre.GovernorObjectPath)
                    {
                        return prop switch
                        {
                            "Enabled" => (0, $"b {(govPerf ? "true" : "false")}\n", ""),
                            "LoadTargetMin" => (0, "d 0.5\n", ""),
                            "LoadTargetMax" => (0, "d 0.65\n", ""),
                            "TemperatureThrottling" => (0, $"u {govThr}\n", ""),
                            "TemperatureRecovery" => (0, $"u {govRec}\n", ""),
                            _ => (1, "", "unknown prop"),
                        };
                    }
                    if (path == HardwareCentre.GovernorRangeAllowedPath)
                        return (0, $"u {(prop == "Min" ? govAllowMin : govAllowMax)}\n", "");
                    if (path == HardwareCentre.GovernorRangeInitialPath)
                        return (0, $"u {(prop == "Min" ? govInitMin : govInitMax)}\n", "");
                    if (path == HardwareCentre.GovernorRangeCurrentPath)
                        return (0, $"u {(prop == "Min" ? govCurMin : govCurMax)}\n", "");
                }
                if (args[1] == "set-property" && args[5] == "Enabled")
                {
                    writeCalls++;
                    govPerf = args[7] == "true";
                    return (0, "", "");
                }
                if (args[1] == "call" && args[5] == "SetRange")
                {
                    writeCalls++;
                    govCurMin = int.Parse(args[7], CultureInfo.InvariantCulture);
                    govCurMax = int.Parse(args[8], CultureInfo.InvariantCulture);
                    return (0, "", "");
                }
                if (args[1] == "call" && args[5] == "SetTemperatureThresholds")
                {
                    writeCalls++;
                    govThr = int.Parse(args[7], CultureInfo.InvariantCulture);
                    govRec = int.Parse(args[8], CultureInfo.InvariantCulture);
                    return (0, "", "");
                }
            }
            return (1, "", "not available in mock");
        }

        var mockEnv = new HardwareProbeEnvironment(sys, proc, etc, state, MockRunner);
        var snap = HardwareCentre.Probe(mockEnv);

        check(snap.Cpu.ActualAvgMHz == 2500 && snap.Cpu.LimitMinMHz == 800 && snap.Cpu.LimitMaxMHz == 3200,
            "Hardware Centre reads actual CPU clocks vs requested cpufreq limits");
        check(!snap.Gpu.ActualClockReliable && snap.Gpu.ActualClockMHz is null && snap.Gpu.OdRangeMaxMHz == 2230,
            "Hardware Centre rejects bogus Cyan Skillfish SMU GPU clocks instead of inventing values");
        check(snap.Sensors.Any(s => s.Available && s.Source == "k10temp" && s.DisplayValue == "54.5 °C") &&
              snap.Sensors.Any(s => s.Available && s.Source == "bc250_vrm" && s.Category == "Power" && s.DisplayValue == "65.0 W") &&
              snap.Sensors.Any(s => !s.Available && s.Source == "amdgpu" && s.DisplayValue == "Unavailable") &&
              !snap.Sensors.Any(s => s.Available && s.Source == "amdgpu" && s.NumericValue > 5000),
            "Hardware Centre surfaces real k10temp/bc250_vrm sensors and marks bogus amdgpu SMU sensors Unavailable");
        check(snap.Fans.Count == 1 && snap.Fans[0].Name == "Pump Fan" && snap.Fans[0].Rpm == 2120,
            "Hardware Centre skips disconnected 0-RPM headers and reports active fan RPMs");
        check(snap.Capabilities.Findings.Any(f => f.Id == "mglru_min_ttl_ms" && f.Status == "warn" && f.Value == "100") &&
              snap.Capabilities.Findings.Any(f => f.Id == "compact_unevictable_allowed" && f.Status == "ok"),
            "Hardware Centre doctor detects bc250-fixes min_ttl_ms=100 warning and compact_unevictable_allowed=0 OK");
        check(snap.Governor.Available && snap.Governor.AllowedMinMHz == 500 && snap.Governor.AllowedMaxMHz == 2230 &&
              snap.Governor.InitialMinMHz == 500 && snap.Governor.CurrentMaxMHz == 2230,
            "Hardware Centre distinguishes governor Allowed, Initial, and Current frequency ranges");

        // Read-only by default gate
        var blocked = HardwareCentre.ApplyGovernorRange(allowControl: false, 1000, 1800, mockEnv);
        check(!blocked.Ok && writeCalls == 0, "Governor writes are blocked when read-only default mode is active");

        // Out-of-bounds rejection even when unlocked
        var oob = HardwareCentre.ApplyGovernorRange(allowControl: true, 400, 2500, mockEnv);
        check(!oob.Ok && writeCalls == 0, "Governor writes outside Allowed bounds are strictly rejected");

        // Valid bounded write + automatic previous snapshot + restore previous + restore initial
        var okRange = HardwareCentre.ApplyGovernorRange(allowControl: true, 1000, 1800, mockEnv);
        var okPerf = HardwareCentre.SetPerformanceMode(allowControl: true, true, mockEnv);
        check(okRange.Ok && okPerf.Ok && govCurMin == 1000 && govCurMax == 1800 && govPerf,
            "Unlocked bounded governor writes succeed within Allowed bounds and snapshot previous state");

        var prevRestored = HardwareCentre.RestoreGovernorPrevious(allowControl: true, mockEnv);
        check(prevRestored.Ok && govCurMin == 500 && govCurMax == 2230 && !govPerf,
            "Restore Previous reverts governor range and performance mode to pre-edit snapshot");

        HardwareCentre.ApplyGovernorRange(allowControl: true, 1200, 1600, mockEnv);
        HardwareCentre.SetPerformanceMode(allowControl: true, true, mockEnv);
        var initRestored = HardwareCentre.RestoreGovernorInitial(allowControl: true, mockEnv);
        check(initRestored.Ok && govCurMin == 500 && govCurMax == 2230 && !govPerf,
            "Restore Initial resets governor to startup defaults");

        // Graceful fallback when D-Bus daemon is absent
        Directory.CreateDirectory(Path.Combine(etc, "cyan-skillfish-governor-smu"));
        File.WriteAllText(Path.Combine(etc, "cyan-skillfish-governor-smu/config.toml"),
            "[frequency-range]\nmin = 500\nmax = 2200\n[temperature]\nthrottling = 88\nthrottling_recovery = 82\n");
        var offlineEnv = new HardwareProbeEnvironment(sys, proc, etc, state, (_, _, _) => (1, "", "No such file"));
        var offlineSnap = HardwareCentre.Probe(offlineEnv);
        check(!offlineSnap.Governor.Available && !offlineSnap.Governor.CanControl && offlineSnap.Governor.AllowedMaxMHz == 2200,
            "Governor falls back gracefully to read-only config.toml when D-Bus is unavailable");

        // Preferences default to read-only & opt-in telemetry off
        var prefs = new Preferences();
        check(!prefs.Hardware.AllowGovernorControl && !prefs.Hardware.TelemetryLogEnabled && !prefs.Hardware.FrameGenGpuTiming,
            "HardwarePreferences default safely to read-only governor and opt-in telemetry off");
    }
}
