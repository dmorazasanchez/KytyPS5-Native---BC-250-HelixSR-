using System.Diagnostics;

namespace KytyPS5;

internal static class RuntimeTuningVerification
{
    private static readonly string[] Keys =
    [
        "KYTY_FRAMEGEN_EDGE", "KYTY_FRAMEGEN_LOCAL", "KYTY_FRAMEGEN_PG", "KYTY_FRAMEGEN_STEADY",
        "KYTY_APR_LOOKAHEAD", "KYTY_APR_FADVISE",
    ];

    public static void Run(string root, string? bundle, Action<bool, string> check)
    {
        Game Fixture(string name, string title = GameRuntimeTuning.TitleId, string version = GameRuntimeTuning.Version)
        {
            var path = Path.Combine(root, name);
            Directory.CreateDirectory(Path.Combine(path, "sce_sys"));
            File.WriteAllText(Path.Combine(path, "sce_sys", "param.json"), $$"""{"titleId":"{{title}}","contentVersion":"{{version}}"}""");
            var eboot = Path.Combine(path, "eboot.bin");
            File.WriteAllText(eboot, "fixture");
            return Game.Read(eboot);
        }

        var game = Fixture("PPSA38500 profile fixture");
        var second = Fixture("Second PPSA38500 install");
        var unsupported = Fixture("Unsupported game", "PPSA00000");
        var older = Fixture("Unsupported PPSA38500 version", version: "01.000.000");
        var profile = KytyBridge.ProfileFile(game.TitleId, game.Path);
        var menu = profile + ".menu.json";
        File.WriteAllText(profile, """{"framegen":"fsr3","fg_mode":"off","futureOption":"keep me"}""");
        File.WriteAllText(menu, """{"upscaler":"hlx_fsr4","framegen":"fsr3"}""");

        void Update(Action<Dictionary<string, string>> edit) =>
            KytyBridge.UpdateProfile(game.TitleId, game.Path, edit, clearMenuPreferences: false);
        KytyBridge.Command Build(Game target) => KytyBridge.Build(target.Path, target.TitleId);
        static bool Matches(IReadOnlyDictionary<string, string?> env, params string[] expected) =>
            Keys.Select(key => env.GetValueOrDefault(key)).SequenceEqual(expected);

        static string? Present(KytyBridge.Command c) => c.Arguments.SkipWhile(a => a != "--present-mode").Skip(1).FirstOrDefault();
        check(Present(Build(second)) == "Fifo", "Fresh PPSA38500 launch requests FIFO");
        Update(v => v["KYTY_NATIVE_PSSR"] = "taa");
        check(Build(game).Environment.GetValueOrDefault("KYTY_NATIVE_PSSR") == "taa" &&
              !Build(second).Environment.ContainsKey("KYTY_NATIVE_PSSR"), "The TAA input selection survives upstream cleanup only for its saved profile");
        Update(v => v.Remove("KYTY_NATIVE_PSSR"));
        void Wolverine(string pssr, string fg) => KytyBridge.UpdateProfile("PPSA03671", second.Path,
            v => { v["KYTY_NATIVE_PSSR"] = pssr; v["framegen"] = fg; v["fg_mode"] = "off"; }, clearMenuPreferences: false);
        Wolverine("hlx-hdr", "mako_program");
        var wolverine = KytyBridge.Build(second.Path, "PPSA03671").Environment;
        check(wolverine.GetValueOrDefault("KYTY_NATIVE_PSSR") == "hlx-hdr" && wolverine.GetValueOrDefault("KYTY_FRAMEGEN") == "mako" &&
              wolverine.GetValueOrDefault("KYTY_MAKO_FG_VARIANT") == "program", "PPSA03671 asks for PSSR and MAKO Program explicitly");
        Wolverine("auto", "native_motion");
        wolverine = KytyBridge.Build(second.Path, "PPSA03671").Environment;
        check(!wolverine.ContainsKey("KYTY_NATIVE_PSSR") && wolverine.GetValueOrDefault("KYTY_FRAMEGEN") == "fsr3" &&
              wolverine.GetValueOrDefault("KYTY_FRAMEGEN_BACKEND") == "native-motion", "PPSA03671 Auto passes no PSSR request; native motion maps to its backend");
        Update(v => { v["present"] = "Mailbox"; v["KYTY_VRR"] = "0"; v["KYTY_PRESENT_TILED_IMPORT"] = "0"; v["KYTY_FRAMEGEN_RECONSTRUCT"] = "0"; });
        var alternate = Build(game);
        check(Present(alternate) == "Mailbox" && alternate.Environment.GetValueOrDefault("KYTY_VRR") == "0" &&
              alternate.Environment.GetValueOrDefault("KYTY_PRESENT_TILED_IMPORT") == "0" &&
              alternate.Environment.GetValueOrDefault("KYTY_FRAMEGEN_RECONSTRUCT") == "0", "Per-game Mailbox, VRR, tiled import and reconstruction overrides survive");
        Update(v => { foreach (var k in new[] { "present", "KYTY_VRR", "KYTY_PRESENT_TILED_IMPORT", "KYTY_FRAMEGEN_RECONSTRUCT" }) v.Remove(k); });
        check(!Build(game).Environment.ContainsKey("KYTYPS5_VICE_SUITE"), "Vice Suite stays off by default");
        Update(v => v["vice_suite"] = "true");
        check(Build(game).Environment.GetValueOrDefault("KYTYPS5_VICE_SUITE") == "1" &&
              !Build(second).Environment.ContainsKey("KYTYPS5_VICE_SUITE"), "Vice Suite is requested only for its saved PPSA38500 profile");
        Update(v => v.Remove("vice_suite"));
        var defaults = new[] { "1", "0.5,0.10,0.30", "1", "1", "2", "random" };
        check(Matches(Build(game).Environment, defaults), "Legacy PPSA38500 profiles receive the validated correction and APR defaults");
        Update(values =>
        {
            values["fg_edge"] = "0";
            values[GameRuntimeTuning.Strength] = "0.7";
            values["fg_pg"] = "0";
            values[GameRuntimeTuning.Lookahead] = "0";
            values[GameRuntimeTuning.Advice] = "sequential";
        });
        var enabled = Build(game);
        check(Matches(enabled.Environment, "0", "0.7,0.10,0.30", "0", "1", "0", "sequential") &&
              enabled.Environment["KYTY_NATIVE_GPU_PM4_MODE"] == "upstream",
            "Saved per-game choices reach the launcher environment after upstream filtering");
        check(Matches(Build(second).Environment, defaults), "A second install keeps its independent runtime settings");

        Update(values => values[GameRuntimeTuning.Master] = "0");
        var disabled = Build(game);
        check(Matches(disabled.Environment, "0", "0,0.10,0.30", "0", "0", "0", "sequential") &&
              disabled.Environment["KYTY_FRAMEGEN"] == "fsr3",
            "Master Off disables all corrections while leaving native frame generation enabled");
        Update(values => values[GameRuntimeTuning.Master] = "1");
        check(Matches(Build(game).Environment, "0", "0.7,0.10,0.30", "0", "1", "0", "sequential"),
            "Turning the master back on restores individual choices");
        Update(values => values[GameRuntimeTuning.Local] = "0");
        check(Build(game).Environment["KYTY_FRAMEGEN_LOCAL"] == "0,0.10,0.30" &&
              GameRuntimeTuning.LocalStrength(KytyBridge.Load(game.TitleId, game.Path)) == 0.7,
            "Local Off preserves the saved strength");

        Update(values => values[GameRuntimeTuning.Strength] = "0.86");
        check(GameRuntimeTuning.LocalStrength(KytyBridge.Load(game.TitleId, game.Path)) == 0.9,
            "Local strength is quantized to 0.1 steps");
        Update(GameRuntimeTuning.RestoreDefaults);
        var restored = KytyBridge.Load(game.TitleId, game.Path);
        var restoredCommand = Build(game);
        check(Matches(restoredCommand.Environment, defaults) && !restored.Keys.Any(GameRuntimeTuning.IsSetting) &&
              restored["futureOption"] == "keep me" && File.Exists(menu) && restored["upscaler"] == "hlx_fsr4",
            "Restore Defaults removes tuning overrides while preserving legacy keys and in-game choices");
        check(new[] { unsupported, older }.All(g => !Keys.Any(Build(g).Environment.ContainsKey)),
            "Unsupported titles and game versions receive no title-specific environment settings");

        if (!OperatingSystem.IsLinux() || bundle is null || !File.Exists(Path.Combine(bundle, "selector-relocated.sh"))) return;
        var staged = Path.Combine(root, "selector fixture");
        var launcher = Path.Combine(staged, "selector-relocated.sh");
        Directory.CreateDirectory(Path.Combine(staged, "emulator"));
        File.Copy(Path.Combine(bundle, "selector-relocated.sh"), launcher);
        foreach (var file in new[] { "prepare-runtime.py", "runtime-implementation.py", "runtime-settings.json" })
            File.Copy(Path.Combine(bundle, file), Path.Combine(staged, file));
        foreach (var name in new[] { "kyty_emulator_auto_upscaler", "kyty_emulator_gta_vi", "kyty_emulator_taa" })
        {
            var stub = Path.Combine(staged, "emulator", name);
            File.WriteAllText(stub, "#!/bin/sh\nexit 0\n");
            File.SetUnixFileMode(stub, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
        }
        var profiles = Path.Combine("upscalers", "title-profiles");
        Directory.CreateDirectory(Path.Combine(staged, profiles));
        foreach (var file in Directory.EnumerateFiles(Path.Combine(bundle, profiles), "PPSA38500-*.json"))
            File.Copy(file, Path.Combine(staged, profiles, Path.GetFileName(file)));
        var scan = Path.Combine(staged, "scan.json");
        File.Copy(Path.Combine(staged, profiles, "PPSA38500-01.002.001-4a8b2d1dc72d.json"), scan);
        var scanner = Path.Combine(staged, "scanner.py");
        File.WriteAllText(scanner, "from pathlib import Path\nprint(Path(__file__).with_name('scan.json'))\n");
        var data = Path.Combine(staged, "data");
        var dlls = Path.Combine(data, "upscalers", "dlls", "hlx");
        Directory.CreateDirectory(dlls);
        File.WriteAllText(Path.Combine(dlls, "amd_fidelityfx_upscaler_dx12.dll"), "");
        File.WriteAllText(Path.Combine(dlls, "amd_fidelityfx_upscaler_vk.dll"), "");
        var helper = Path.Combine(data, "upscalers", "helper");
        Directory.CreateDirectory(helper);
        File.WriteAllText(Path.Combine(helper, "hlx_server.exe.so"), "");
        var proton = Path.Combine(data, "upscalers", "proton", "bin");
        Directory.CreateDirectory(proton);
        var wine = Path.Combine(proton, "wine");
        File.WriteAllText(wine, "#!/bin/sh\nexit 0\n");
        File.SetUnixFileMode(wine, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);


        IReadOnlyDictionary<string, string?> DryRun(KytyBridge.Command command, bool fallback = false)
        {
            var start = new ProcessStartInfo("/bin/bash") { UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true };
            start.Environment.Clear();
            start.Environment["PATH"] = "/usr/bin:/bin";
            start.Environment["HOME"] = staged;
            start.Environment["KYTYPS5_DATA_ROOT"] = data;
            start.Environment["KYTYPS5_BUNDLE_ROOT"] = staged;
            start.Environment["KYTYPS5_UPSCALER_SCANNER"] = scanner;
            start.Environment["KYTY_EMULATOR_SELECTOR_DRY_RUN"] = "1";
            foreach (var (key, value) in command.Environment)
                if (!fallback || !Keys.Contains(key)) start.Environment[key] = value;
            start.ArgumentList.Add(launcher);
            foreach (var arg in command.Arguments) start.ArgumentList.Add(arg);
            using var process = Process.Start(start)!;
            var output = process.StandardOutput.ReadToEndAsync();
            var error = process.StandardError.ReadToEndAsync();
            if (!process.WaitForExit(10000))
            {
                process.Kill(entireProcessTree: true);
                throw new TimeoutException("Runtime selector dry run timed out.");
            }
            if (process.ExitCode != 0) throw new InvalidOperationException(error.GetAwaiter().GetResult());
            return output.GetAwaiter().GetResult().Split('\n').Where(line => line.StartsWith("KYTY_", StringComparison.Ordinal))
                .Select(line => line.Split('=', 2)).ToDictionary(parts => parts[0], parts => (string?)parts[1], StringComparer.Ordinal);
        }

        check(GameRuntimeTuning.SupportsExecutable(game, scan, staged) &&
              !GameRuntimeTuning.SupportsExecutable(unsupported, scan, staged) &&
              !GameRuntimeTuning.SupportsExecutable(older, scan, staged),
            "The launcher exposes tuning only for a matching tested executable");
        var selectorDefaults = DryRun(restoredCommand, fallback: true);
        check(Matches(selectorDefaults, defaults), "The selector uses the validated defaults when no overrides are supplied");
        var selectorDisabled = DryRun(disabled);
        check(Matches(selectorDisabled, "0", "0,0.10,0.30", "0", "0", "0", "sequential") &&
              selectorDisabled.GetValueOrDefault("KYTY_FRAMEGEN") == "fsr3",
            "All six values including explicit zero survive selector sanitization and keep FSR 3.1 enabled");
        var startWithoutFg = new Dictionary<string, string?>(enabled.Environment) { ["KYTY_FRAMEGEN"] = "off" };
        var selectorFgOff = DryRun(enabled with { Environment = startWithoutFg });
        check(Matches(selectorFgOff, "0", "0.7,0.10,0.30", "0", "1", "0", "sequential") &&
              selectorFgOff.GetValueOrDefault("KYTY_FRAMEGEN") == "off",
            "Correction settings stay available for the PS menu when native frame generation starts off");
        foreach (var (size, lines, fg) in new (string, string?, string)[]
                 { ("3840x2160", null, "fsr3"), ("2560x1440", "1440", "fsr3"), ("1920x1080", "1080", "fsr3"),
                   ("3200x1800", "1800", "off"), ("1280x720", null, "off") })
        {
            Update(values =>
            {
                values["resolution"] = size == "1280x720" ? size : "2560x1440";
                values["upscale_output"] = size == "1280x720" ? "display" : size;
            });
            var selected = DryRun(Build(game));
            check(selected.GetValueOrDefault("KYTY_UPSCALE_OUTPUT") == lines && selected.GetValueOrDefault("KYTY_FRAMEGEN") == fg &&
                  !selected.ContainsKey("KYTY_FRAMEGEN_WORKING_HEIGHT") && !selected.ContainsKey("KYTY_FRAMEGEN_GUIDE_HEIGHT"),
                $"PPSA38500 launcher resolves the FG output for {size}");
        }
        Update(values =>
        {
            values.Remove("resolution");
            values.Remove("upscale_output");
        });
        for (var mode = 0; mode <= 3; mode++)
        {
            var advice = new[] { "normal", "random", "sequential" }[mode % 3];
            var preset = new[] { "performance", "balanced", "quality" }[mode % 3];
            Update(values =>
            {
                values[GameRuntimeTuning.Lookahead] = mode.ToString(System.Globalization.CultureInfo.InvariantCulture);
                values[GameRuntimeTuning.Advice] = advice;
                values["upscale_preset"] = preset;
            });
            var launch = DryRun(Build(game));
            check(Matches(launch, "1", "0.5,0.10,0.30", "1", "1",
                    mode.ToString(System.Globalization.CultureInfo.InvariantCulture), advice),
                $"Selector propagates APR mode {mode} with {advice} advice");
            if (mode < 3)
                check(!launch.ContainsKey("KYTY_FRAMEGEN_WORKING_HEIGHT") && !launch.ContainsKey("KYTY_FRAMEGEN_GUIDE_HEIGHT") &&
                      launch["KYTY_FRAMEGEN_REQUIRE_HUDLESS"] == "1" &&
                      launch["KYTY_RENDER_PRESET_PATCH"]!.EndsWith($"-{preset}-jitter32.json", StringComparison.Ordinal) &&
                      launch["KYTY_GTA_TAA_MASK"] == "1" && launch["KYTY_HLX_EARLY_GUIDES"] == "1" && launch["KYTY_HLX_DESPECKLE"] == "1",
                    $"The {preset} profile uses output-relative HUD-less FG, 32-phase jitter, early guides, the history mask and despeckle");
        }
        Update(values =>
        {
            values.Remove(GameRuntimeTuning.Lookahead);
            values.Remove(GameRuntimeTuning.Advice);
            values[ImplementationSettings.Preset] = "mastag";
        });
        var mastag = DryRun(Build(game));
        check(mastag["KYTY_AMM_POOL_POLICY"] == "mastag" && mastag["KYTY_AMM_RENDERER_BATCH"] == "1" &&
              mastag["KYTY_NATIVE_GPU_STREAM_VM_RENEW"] == "1" && mastag["KYTY_APR_LOOKAHEAD"] == "3" &&
              mastag["KYTY_APR_FADVISE"] == "normal" && mastag["KYTY_UPSCALER"] == "hlx_fsr4" &&
              mastag["KYTY_FRAMEGEN"] == "fsr3" && !mastag.ContainsKey("KYTY_NATIVE_GPU_VM_COMPLETION"),
            "MastaG uses the integrated allocation, batching, renewal and measured APR on the Helix-capable core");
        Update(values =>
        {
            values[GameRuntimeTuning.Lookahead] = "0";
            values[GameRuntimeTuning.Advice] = "sequential";
            values[GameRuntimeTuning.Master] = "0";
            values["tuning:KYTY_AMM_RENDERER_BATCH"] = "0";
        });
        check(Matches(DryRun(Build(game)), "0", "0,0.10,0.30", "0", "0", "0", "sequential") &&
              DryRun(Build(game))["KYTY_AMM_RENDERER_BATCH"] == "0",
            "Explicit individual choices override MastaG’s preset across all launch layers");
        foreach (var preset in new[] { "superkeka-main", "superkeka-dev" })
        {
            Update(values => values[ImplementationSettings.Preset] = preset);
            var superkeka = DryRun(Build(game));
            check(superkeka["KYTY_AMM_POOL_POLICY"] == preset && superkeka["KYTY_UPSCALER"] == "hlx_fsr4" &&
                  superkeka["KYTY_FRAMEGEN"] == "fsr3" && superkeka.ContainsKey("KYTY_GRAPHICS_SETTINGS"),
                $"{ImplementationSettings.ProfileName(preset)} selects its own allocation strategy and retains Helix, frame generation and game graphics");
        }
        Update(values =>
        {
            ImplementationSettings.ClearOverrides(values);
            values[ImplementationSettings.Preset] = "compatibility";
        });
        var conservative = DryRun(Build(game));
        check(conservative["KYTY_APR_LOOKAHEAD"] == "0" && conservative["KYTY_NATIVE_GPU_VA2"] == "0" &&
              conservative["KYTY_AMM_UNBIND_BATCH"] == "0",
            "Compatibility uses conservative APR, VA and owner unbind settings");
        File.WriteAllText(scan, File.ReadAllText(scan).Replace("0b98a61293", "0b98a61294", StringComparison.Ordinal));
        check(!GameRuntimeTuning.SupportsExecutable(game, scan, staged) &&
              !Keys.Any(DryRun(enabled).ContainsKey),
            "An unverified executable hash hides the controls and prevents selector injection");
    }
}
