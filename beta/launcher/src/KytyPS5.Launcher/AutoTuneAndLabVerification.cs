namespace KytyPS5;

internal static class AutoTuneAndLabVerification
{
    public static void Run(string root, Action<bool, string> check)
    {
        var prevState = Environment.GetEnvironmentVariable("KYTYPS5_STATE_ROOT");
        var labState = Path.Combine(root, "autotune-lab-state");
        Directory.CreateDirectory(labState);
        Environment.SetEnvironmentVariable("KYTYPS5_STATE_ROOT", labState);
        try
        {
            var yoteiDir = Path.Combine(root, "yotei-test");
            Directory.CreateDirectory(yoteiDir);
            var yoteiEboot = Path.Combine(yoteiDir, "eboot.bin");
            File.WriteAllText(yoteiEboot, "stub");
            var yotei = new Game("Ghost of Yotei", "PPSA26344", "01.000.000", yoteiEboot, null, null);

            var gtaDir = Path.Combine(root, "gtavi-test");
            Directory.CreateDirectory(gtaDir);
            var gtaEboot = Path.Combine(gtaDir, "eboot.bin");
            File.WriteAllText(gtaEboot, "stub");
            var gtavi = new Game("Grand Theft Auto VI", "PPSA38500", "01.000.000", gtaEboot, null, null);

            // 1. Refuse insufficient samples (never invent settings)
            var shortCsv = Path.Combine(labState, "short.csv");
            File.WriteAllText(shortCsv,
                "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms\n" +
                "1.0,28.0,28.0,0.0,35.7,42.0,48.0,55.0,3400,,68.0,45.0,512.0,13400.0,14100.0,8.5,12.0,35.0,2.0,4.1,0.0\n" +
                "2.0,27.5,27.5,0.0,36.3,43.0,49.0,58.0,3400,,69.0,45.0,512.0,13450.0,14200.0,9.0,14.0,36.0,2.1,4.2,0.0\n");
            var shortSummary = AutoTune.ParseTrace(shortCsv);
            check(shortSummary is { SampleCount: 2, SourceFormat: "telemetry_csv" },
                "AutoTune parses telemetry CSV cleanly and counts real samples");
            var shortRec = AutoTune.Analyze(yotei, KytyBridge.Load(yotei.TitleId, yotei.Path), shortSummary);
            check(!shortRec.HasEnoughEvidence && shortRec.ProposedChanges.Count == 0,
                "AutoTune refuses to propose changes when fewer than 10 measured samples exist");

            // 2. High GTT + VA wait + heavy 4K Helix trace produces conservative memory & pacing recommendations
            var heavyLines = new List<string>
            {
                "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms",
            };
            for (var i = 1; i <= 15; i++)
            {
                heavyLines.Add($"{i}.0,26.0,52.0,50.0,38.4,44.2,51.0,62.0,3400,,71.0,49.0,512.0,{13200 + i * 20}.0,14400.0,7.2,18.0,34.5,3.0,4.2,2.1");
            }
            var heavyCsv = Path.Combine(labState, "heavy.csv");
            File.WriteAllLines(heavyCsv, heavyLines);
            var heavyTrace = AutoTune.ParseTrace(heavyCsv);
            check(heavyTrace is { SampleCount: 15, PeakGttMiB: 13500.0, RenderedFpsMedian: 26.0, DisplayedFpsMedian: 52.0 },
                "AutoTune parses full telemetry CSV peaks, rendered/displayed FPS, and GPU timings accurately");

            var yoteiVals = new Dictionary<string, string>(KytyBridge.Load(yotei.TitleId, yotei.Path), StringComparer.Ordinal)
            {
                ["zswap_shrinker"] = "disabled",
                ["framegen"] = "auto",
                ["upscale_output"] = "3840x2160",
                ["upscale_preset"] = "ultra_quality",
                ["KYTY_AMM_VA_BATCH"] = "0",
                ["KYTY_AMM_DEMOTE"] = "0",
            };
            var yoteiRec = AutoTune.Analyze(yotei, yoteiVals, heavyTrace);
            check(yoteiRec.HasEnoughEvidence &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "zswap_shrinker" && c.ProposedValue == "auto") &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "framegen" && c.ProposedValue == "off") &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "upscale_output" && c.ProposedValue == "2560x1440") &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "upscale_preset" && c.ProposedValue == "quality") &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "KYTY_AMM_VA_BATCH" && c.ProposedValue == "1") &&
                  yoteiRec.ProposedChanges.Any(c => c.Key == "KYTY_AMM_DEMOTE" && c.ProposedValue == "1"),
                "AutoTune recommends conservative BC-250 memory, FG, 1440p, 1-tier preset step-down, and AMM/VA fixes from measured evidence");

            // 3. GTA VI zswap shrinker safeguard & locked 29.94 FPS (NTSC 30Hz) no-false-downgrade check
            var locked30Lines = new List<string>
            {
                "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms",
            };
            for (var i = 1; i <= 15; i++)
                locked30Lines.Add($"{i}.0,29.94,59.87,50.0,33.40,33.93,39.73,45.0,3400,,68.0,45.0,504.0,11258.0,14400.0,1.45,35.0,12.0,2.0,6.25,2.21");
            var locked30Csv = Path.Combine(labState, "gta-locked30.csv");
            File.WriteAllLines(locked30Csv, locked30Lines);
            var locked30Trace = AutoTune.ParseTrace(locked30Csv);

            var gtaVals = new Dictionary<string, string>(KytyBridge.Load(gtavi.TitleId, gtavi.Path), StringComparer.Ordinal)
            {
                ["zswap_shrinker"] = "enabled",
                ["upscale_output"] = "3840x2160",
                ["upscale_preset"] = "quality",
            };
            var gtaRec = AutoTune.Analyze(gtavi, gtaVals, locked30Trace);
            var hlxChange = gtaRec.ProposedChanges.FirstOrDefault(c => c.Key == "upscale_output");
            check(gtaRec.ProposedChanges.Any(c => c.Key == "zswap_shrinker" && c.ProposedValue == "auto") &&
                  !gtaRec.ProposedChanges.Any(c => c.Key == "upscale_preset") &&
                  hlxChange is not null && hlxChange.Evidence.Contains("6.25 ms", StringComparison.Ordinal),
                "AutoTune enforces GTA VI zswap safeguard even below 12.8 GiB, avoids false downgrade at 29.94 FPS, and formats Helix ms accurately");

            // 3b. ASTRO BOT fixed-4K template guard: never recommend 1440p upscale_output on PPSA21567
            var astroDir = Path.Combine(root, "astro-test");
            Directory.CreateDirectory(astroDir);
            var astroEboot = Path.Combine(astroDir, "eboot.bin");
            File.WriteAllText(astroEboot, "stub");
            var astro = new Game("ASTRO BOT", "PPSA21567", "01.018.000", astroEboot, null, null);
            var astroLines = new List<string>
            {
                "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms",
            };
            for (var i = 1; i <= 15; i++)
                astroLines.Add($"{i}.0,50.0,50.0,0.0,20.0,22.0,23.5,25.0,3840,,55.0,95.0,504.0,13260.0,14100.0,0.0,0.0,0.5,0.0,4.89,0.0");
            var astroCsv = Path.Combine(labState, "astro-fixed4k.csv");
            File.WriteAllLines(astroCsv, astroLines);
            var astroTrace = AutoTune.ParseTrace(astroCsv);
            var astroVals = new Dictionary<string, string>(KytyBridge.Load(astro.TitleId, astro.Path), StringComparer.Ordinal)
            {
                ["upscale_output"] = "3840x2160",
                ["upscale_preset"] = "quality",
                ["framegen"] = "off",
            };
            var astroRec = AutoTune.Analyze(astro, astroVals, astroTrace);
            check(!astroRec.ProposedChanges.Any(c => c.Key == "upscale_output"),
                "AutoTune respects ASTRO BOT (PPSA21567) fixed-4K render templates and does not propose 1440p upscale_output");

            // 4. Reversible apply & one-click rollback restores exact original profile
            KytyBridge.Save(yotei.TitleId, yotei.Path, yoteiVals);
            var (applied, _, backupPath) = AutoTune.ApplyChanges(yotei, yoteiRec.ProposedChanges);
            var afterApply = KytyBridge.Load(yotei.TitleId, yotei.Path);
            check(applied && backupPath is not null && File.Exists(backupPath) &&
                  afterApply["upscale_output"] == "2560x1440" && afterApply["framegen"] == "off",
                "AutoTune applies conservative changes and writes a timestamped pre-change backup");

            var (reverted, _) = AutoTune.RevertLast(yotei);
            var afterRevert = KytyBridge.Load(yotei.TitleId, yotei.Path);
            check(reverted && afterRevert["upscale_output"] == "3840x2160" && afterRevert["framegen"] == "auto" &&
                  afterRevert["zswap_shrinker"] == "disabled",
                "AutoTune one-click rollback restores exact pre-AutoTune per-game settings");

            // 5. Presets (Fidelity / Balanced / Performance) respect BC-250 rules
            var perfPreset = AutoTune.BuildPreset("performance", yotei, yoteiVals);
            var fidPreset = AutoTune.BuildPreset("fidelity", yotei, yoteiVals);
            check(perfPreset.Changes.Any(c => c.Key == "upscale_preset" && c.ProposedValue == "performance") &&
                  fidPreset.Changes.Any(c => c.Key == "framegen" && c.ProposedValue == "off"),
                "BC-250 Performance and Fidelity presets generate accurate diffs");

            // 6. FrameTimes CSV fallback parser (leaves unmeasured memory columns strictly null)
            var ftCsv = Path.Combine(labState, "frametimes.csv");
            var ftLines = new List<string> { "frame,ms" };
            for (var i = 1; i <= 40; i++) ftLines.Add($"{i},{(i % 5 == 0 ? "36.0" : "30.0")}");
            File.WriteAllLines(ftCsv, ftLines);
            var ftTrace = AutoTune.ParseTrace(ftCsv);
            check(ftTrace is { SourceFormat: "frametimes_csv", SampleCount: 40, PeakGttMiB: null, MeanHlxGpuMs: null } &&
                  ftTrace.P50Ms is >= 29.9 and <= 30.1 && ftTrace.P95Ms is >= 35.9 and <= 36.1,
                "Frametimes CSV parser computes exact percentiles and leaves unmeasured GPU/memory fields null");

            // 7. Graphics Lab: save two runs with PNG screenshots, compare deltas & settings diffs
            var pngBytes = Convert.FromBase64String(
                "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=");
            var shotA = Path.Combine(labState, "native.png");
            var shotB = Path.Combine(labState, "helix.png");
            File.WriteAllBytes(shotA, pngBytes);
            File.WriteAllBytes(shotB, pngBytes);

            var smoothLines = new List<string>
            {
                "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms",
            };
            for (var i = 1; i <= 15; i++)
            {
                smoothLines.Add($"{i}.0,38.0,76.0,50.0,26.3,29.1,32.0,36.0,3400,,68.0,46.0,512.0,11800.0,13100.0,0.4,10.0,8.0,1.5,2.4,1.8");
            }
            var smoothCsv = Path.Combine(labState, "smooth.csv");
            File.WriteAllLines(smoothCsv, smoothLines);

            var runA = GraphicsLab.SaveImportedRun(yotei.TitleId, yotei.Name, yotei.Version, "Native 1440 TAA",
                heavyCsv, shotA, new Dictionary<string, string> { ["upscaler"] = "game", ["framegen"] = "off" });
            var runB = GraphicsLab.SaveImportedRun(yotei.TitleId, yotei.Name, yotei.Version, "HelixSR FSR4 + FG",
                smoothCsv, shotB, new Dictionary<string, string> { ["upscaler"] = "hlx_fsr4", ["framegen"] = "fsr3" });
            check(runA is not null && runB is not null && runA.ScreenshotPath is not null && runB.ScreenshotPath is not null,
                "Graphics Lab persists local A/B runs with traces, screenshots, and metadata");

            var cmp = GraphicsLab.Compare(runA!, runB!);
            var fpsDelta = cmp.Metrics.FirstOrDefault(m => m.Name.Contains("Rendered FPS"));
            var gttDelta = cmp.Metrics.FirstOrDefault(m => m.Name.Contains("Peak GTT"));
            check(fpsDelta is { Delta: 12.0 } && gttDelta is { Delta: -1700.0 } && cmp.SettingsDiff.Count == 2,
                "Graphics Lab computes exact signed FPS/memory deltas and settings diffs between Run A and Run B");

            var listed = GraphicsLab.ListRuns(yotei.TitleId);
            check(listed.Count == 2, "Graphics Lab lists saved runs cleanly per Title ID");
        }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_STATE_ROOT", prevState);
        }
    }
}
