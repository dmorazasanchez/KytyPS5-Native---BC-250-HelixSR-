using System.Text.Json;

namespace KytyPS5;

internal static class Verification
{
    public static int Run()
    {
        var root = Path.Combine(Path.GetTempPath(), "kytyps5-verify-" + Guid.NewGuid().ToString("N"));
        var previous = Environment.GetEnvironmentVariable("KYTYPS5_PROFILE_ROOT");
        var previousConfig = Environment.GetEnvironmentVariable("KYTYPS5_CONFIG_ROOT");
        var previousBundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        var previousXdg = Environment.GetEnvironmentVariable("XDG_CONFIG_HOME");
        Directory.CreateDirectory(root);
        // The generic checks run without the package's per-title defaults; a dedicated check covers them below.
        var testBundle = Path.Combine(root, "bundle");
        Directory.CreateDirectory(testBundle);
        var registry = Path.Combine(previousBundle ?? AppContext.BaseDirectory, "runtime-settings.json");
        File.Copy(registry, Path.Combine(testBundle, "runtime-settings.json"));
        Environment.SetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT", testBundle);
        Environment.SetEnvironmentVariable("KYTYPS5_PROFILE_ROOT", root);
        Environment.SetEnvironmentVariable("KYTYPS5_CONFIG_ROOT", Path.Combine(root, "config"));
        Environment.SetEnvironmentVariable("XDG_CONFIG_HOME", Path.Combine(root, "legacy-config"));
        var passed = 0;
        void Check(bool condition, string name)
        {
            if (!condition) throw new InvalidOperationException("FAILED: " + name);
            Console.WriteLine("PASS: " + name); passed++;
        }
        try
        {
            var folder = Path.Combine(root, "Game with spaces & symbols"); Directory.CreateDirectory(Path.Combine(folder, "sce_sys"));
            var eboot = Path.Combine(folder, "eboot.bin"); File.WriteAllText(eboot, "fixture");
            var metadata = Path.Combine(folder, "sce_sys/param.json");
            File.WriteAllText(metadata, """{"titleId":"PPSA26344","contentVersion":"02.002.000","localizedParameters":{"en-US":{"titleName":"Test Game"}}}""");
            var game = Game.Read(eboot);
            Check(game.Name == "Test Game" && game.TitleId == "PPSA26344" && game.Version == "02.002.000", "PS5 metadata and paths with spaces");
            var settings = new Preferences { GameFolders = [root, folder, folder] };
            Check(Game.Scan(settings).Count == 1, "Nested library scan deduplicates installs");
            settings.ExcludedGames.Add(eboot); Check(Game.Scan(settings).Count == 0, "Excluded games remain excluded");
            Check(KytyBridge.Options.Select(o => o.Id).Distinct().Count() == KytyBridge.Options.Count, "All native setting IDs are unique");
            string[] requiredNativeOptions =
            [
                "upscale_preset", "live_graphics", "KYTY_NATIVE_GPU_ACB_CUS_PER_SH", "KYTY_APR_DIRECT", "KYTY_NATIVE_GPU_TRANSLATE_FAST", "KYTY_EVENT_FLAG_WAKE_UNLOCKED", "KYTY_SYNC_FASTPATH", "archive_reader", "zswap_shrinker", "KYTY_THREAD_LAYOUT",
                "KYTY_AMM_VA_BATCH", "KYTY_NATIVE_GPU_KEPT_REMAP", "KYTY_VBLANK_LEAD_MS", "KYTY_FLIP_RATE",
                "KYTY_NATIVE_GPU_STREAM_SLICE_DW", "KYTY_NATIVE_GPU_STREAM_SLICE_WORK",
                "KYTY_NATIVE_GPU_STREAM_SLICE_MS10", "KYTY_NATIVE_GPU_STREAM_YIELD", "KYTY_NATIVE_GPU_CTX_PRIORITY",
                "KYTY_NATIVE_PSSR", "KYTY_VRR", "KYTY_PRESENT_TILED_IMPORT", "KYTY_FRAMEGEN_RECONSTRUCT",
            ];
            Check(KytyBridge.Options.Count == 145 &&
                  requiredNativeOptions.All(id => KytyBridge.Options.Any(o => o.Id == id)),
                "Complete native settings manifest includes upscaling, memory, and opt-in stream controls");
            Check(KytyBridge.Build(eboot, game.TitleId).Environment["KYTYPS5_ARCHIVE_READER"] == "fast", "Fast archive reader is the default");
            Check(!KytyBridge.Build(eboot, game.TitleId).Environment.ContainsKey("KYTYPS5_RUNTIME_OVERRIDES"), "Default implementation preserves original runtime configuration");
            Check(!KytyBridge.Build(eboot, game.TitleId).Environment.ContainsKey("KYTY_FLIP_RATE"), "The guest controls flip pacing by default");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_FLIP_RATE"] = "0" });
            Check(KytyBridge.Build(eboot, game.TitleId).Environment.GetValueOrDefault("KYTY_FLIP_RATE") == "0",
                "Explicit flip divider zero survives launcher filtering");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_FLIP_RATE"] = "01" });
            Check(!KytyBridge.Build(eboot, game.TitleId).Environment.ContainsKey("KYTY_FLIP_RATE"), "Invalid flip divider is ignored");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["runtime_preset"] = "mastag", ["tuning:KYTY_AMM_SKIP_RESERVED_UNMAP"] = "0" });
            var implementation = KytyBridge.Build(eboot, game.TitleId).Environment;
            Check(implementation["KYTYPS5_RUNTIME_PRESET"] == "mastag" && implementation["KYTYPS5_RUNTIME_OVERRIDES"] == """{"KYTY_AMM_SKIP_RESERVED_UNMAP":"0"}""", "Implementation preset and explicit zero survive launcher filtering");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string>());

            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["archive_reader"] = "compatibility" });
            Check(KytyBridge.Build(eboot, game.TitleId).Environment["KYTYPS5_ARCHIVE_READER"] == "compatibility", "Serial archive fallback is selectable");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["archive_reader"] = "fast" });
            foreach (var hdr in new[] { "auto", "1", "0" })
            {
                if (hdr != "auto") KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["hdr"] = hdr });
                var launch = KytyBridge.Build(eboot, game.TitleId);
                Check(launch.Environment["KYTYPS5_HDR_MODE"] == hdr && launch.Arguments.Contains("--hdr") == (hdr == "1"),
                    $"Game launcher forwards HDR preference {hdr}");
            }
            KytyBridge.Save(null, null, new Dictionary<string, string> { ["resolution"] = "1920x1080", ["fg_mode"] = "adaptive", ["futureKey"] = "keep" });
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "hlx_fsr4", ["upscale_preset"] = "quality", ["upscale_output"] = "3840x2160" });
            var loaded = KytyBridge.Load(game.TitleId, eboot);
            Check(loaded["fg_mode"] == "adaptive" && loaded["futureKey"] == "keep" && loaded["upscaler"] == "hlx_fsr4", "Global inheritance, per-game overrides and unknown values");
            Check(KytyBridge.ProfileFile(game.TitleId, eboot) != KytyBridge.ProfileFile(game.TitleId, Path.Combine(root, "other/eboot.bin")), "Separate profiles for separate installs");
            Directory.CreateDirectory(Path.Combine(testBundle, "title-defaults"));
            foreach (var (id, name, setting) in new[] {
                ("PPSA12544", "KYTY_NATIVE_GPU_DISPLAY_COPY", "1"),
                ("PPSA36082", "KYTY_NATIVE_GPU_DISPLAY_COPY", "1"),
                ("PPSA17599", "KYTY_DIRECT_MEMORY_SHRINK_MB", "3072") })
            {
                var defaultsFile = Path.Combine(testBundle, "title-defaults", id + ".json");
                File.WriteAllText(defaultsFile, System.Text.Json.JsonSerializer.Serialize(new {
                    env = new Dictionary<string, string> { [name] = setting, ["KYTY_PRESENT_DCC_IMPORT"] = "2" }
                }));
                var flags = KytyBridge.Build(eboot, id).Environment;
                Check(flags.GetValueOrDefault(name) == setting && flags.GetValueOrDefault("KYTY_PRESENT_DCC_IMPORT") == "2",
                    "Display and memory settings pass through the launcher for " + id);
                File.Delete(defaultsFile);
            }
            var titleDefaults = Path.Combine(testBundle, "title-defaults", game.TitleId + ".json");
            File.WriteAllText(titleDefaults, """{"framegen":"fsr3","upscale_preset":"performance","upscaler":"game"}""");
            var layered = KytyBridge.Load(game.TitleId, eboot);
            Check(layered["fg_mode"] == "adaptive" && layered["framegen"] == "fsr3" && layered["upscale_preset"] == "quality" &&
                  layered["upscaler"] == "hlx_fsr4", "Shipped title defaults sit between global settings and the player's own choices");
            Check(KytyBridge.Load(game.TitleId, null)["framegen"] != "fsr3", "Title defaults never change the global settings page");
            File.Delete(titleDefaults);
            var command = KytyBridge.Build(eboot, game.TitleId);
            Check(command.Arguments.Contains(eboot) && command.Arguments.Count(a => a == eboot) == 1, "Game path remains a single argument");
            Check(command.Environment["KYTY_NATIVE_GPU_PM4_MODE"] == "upstream" && !command.Environment.ContainsKey("KYTY_NATIVE_GPU_KFD_QUEUES"), "Upstream renderer overrides stay filtered");
            Check(command.Environment["KYTY_SHARP_FG_MODE"] == "adaptive", "Frame generation survives upstream filtering");
            Check(command.Environment["KYTY_NATIVE_UPSCALER_BUILD"] == "1" && command.Environment["KYTY_UPSCALER"] == "hlx_fsr4" && command.Environment["KYTY_UPSCALE_PRESET"] == "quality", "Native upscaling survives upstream filtering");
            File.WriteAllText(metadata, """{"titleId":"PPSA26344","contentVersion":"02.002.000","localizedParameters":{"en-US":{"titleName":"Test Game"}}}""");
            var width = command.Arguments.IndexOf("--screen-width");
            Check(command.Arguments[width + 1] == "3840" && command.Arguments[width + 3] == "2160", "Upscaling output replaces resolution exactly once");
            Check(!command.Environment.ContainsKey("KYTY_UPSCALE_OUTPUT"), "4K output needs no HLX output override");
            Check(!game.SupportsActivityLaunch && !command.Arguments.Contains("--native-rt") &&
                !command.Arguments.Contains("--launch-activity"), "Regular Play leaves optional launch features off");
            File.WriteAllText(metadata, """{"titleId":"PPSA26344","contentVersion":"02.002.000","gameIntent":{"permittedIntents":[null,{"intentType":"launchActivity"}]}}""");
            Check(Game.Read(eboot).SupportsActivityLaunch, "Games declaring a launchActivity intent offer the activity picker");
            var automaticDlc = Path.Combine(folder, "addcont");
            var configuredDlc = Path.Combine(root, "Selected DLC folder");
            Directory.CreateDirectory(automaticDlc);
            Directory.CreateDirectory(configuredDlc);
            string? Arg(List<string> args, string key)
            {
                var index = args.IndexOf(key);
                return index >= 0 ? args[index + 1] : null;
            }
            Check(Arg(KytyBridge.Build(eboot, game.TitleId).Arguments, "--addcont-dir") == automaticDlc,
                "The default launch route discovers addcont beside an extracted game");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["nativeRt"] = "1", ["addcont"] = configuredDlc });
            var activity = KytyBridge.Build(eboot, game.TitleId, "Mission 1");
            Check(activity.Arguments.Contains("--native-rt") && Arg(activity.Arguments, "--launch-activity") == "Mission 1",
                "A native ray tracing toggle and a one-shot activity reach the runtime");
            Check(Arg(activity.Arguments, "--addcont-dir") == configuredDlc &&
                activity.Arguments.Count(a => a == "--addcont-dir") == 1, "An explicit DLC directory overrides automatic discovery");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "hlx_fsr4", ["upscale_preset"] = "ultra_quality", ["upscale_output"] = "2560x1440" });
            var hlx1440 = KytyBridge.Build(eboot, game.TitleId);
            var width1440 = hlx1440.Arguments.IndexOf("--screen-width");
            Check(hlx1440.Environment["KYTY_UPSCALE_OUTPUT"] == "1440" && hlx1440.Environment["KYTY_UPSCALE_PRESET"] == "ultra_quality" &&
                  hlx1440.Arguments[width1440 + 1] == "3840" && hlx1440.Arguments[width1440 + 3] == "2160" &&
                  hlx1440.Arguments.Count(a => a == "--screen-width") == 1, "HLX 1440p output keeps the game at 4K");
            Check(hlx1440.Environment["KYTY_FRAMEGEN"] == "auto", "Native frame generation defaults to automatic (the selector applies it only to supported games)");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "game", ["upscale_output"] = "2560x1440", ["framegen"] = "off" });
            var game1440 = KytyBridge.Build(eboot, game.TitleId);
            var gWidth1440 = game1440.Arguments.IndexOf("--screen-width");
            Check(game1440.Arguments[gWidth1440 + 1] == "2560" && game1440.Arguments[gWidth1440 + 3] == "1440" &&
                  !game1440.Environment.ContainsKey("KYTY_UPSCALE_OUTPUT"),
                "Game-native upscaler applies 2560x1440 output directly to window size instead of forcing 4K");
            var dim4kPerf = KytyBridge.ResolveUpscalingDimensions(new Dictionary<string, string> { ["upscale_output"] = "3840x2160", ["upscale_preset"] = "performance" });
            var dim1440Perf = KytyBridge.ResolveUpscalingDimensions(new Dictionary<string, string> { ["upscale_output"] = "2560x1440", ["upscale_preset"] = "performance" });
            var dimDisp1440 = KytyBridge.ResolveUpscalingDimensions(new Dictionary<string, string> { ["upscale_output"] = "display", ["resolution"] = "2560x1440", ["upscale_preset"] = "balanced" });
            Check(dim4kPerf is { RenderW: 1920, RenderH: 1080, OutputW: 3840, OutputH: 2160 } &&
                  dim1440Perf is { RenderW: 1280, RenderH: 720, OutputW: 2560, OutputH: 1440 } &&
                  dimDisp1440 is { RenderW: 1536, RenderH: 864, OutputW: 2560, OutputH: 1440 },
                "ResolveUpscalingDimensions computes render size relative to chosen output resolution (4K/1440p/display)");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["framegen"] = "fsr3" });
            var dyn = KytyBridge.Build(eboot, game.TitleId);
            Check(dyn.Environment["KYTY_FRAMEGEN"] == "fsr3" && dyn.Environment["KYTY_NATIVE_UPSCALER_BUILD"] == "1", "Native frame generation selects the native build");
            Check(dyn.Environment["KYTY_UPSCALER"] == "auto", "The upscaler defaults to automatic");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "game", ["framegen"] = "off" });
            var off = KytyBridge.Build(eboot, game.TitleId);
            Check(!off.Environment.ContainsKey("KYTY_FRAMEGEN") && !off.Environment.ContainsKey("KYTY_NATIVE_UPSCALER_BUILD"),
                "Game upscaler with frame generation off keeps the production build");
            var demonsFolder = Path.Combine(root, "Demons Souls TAA");
            Directory.CreateDirectory(Path.Combine(demonsFolder, "sce_sys"));
            var demonsEboot = Path.Combine(demonsFolder, "eboot.bin");
            File.WriteAllText(demonsEboot, "fixture");
            File.WriteAllText(Path.Combine(demonsFolder, "sce_sys", "param.json"),
                """{"titleId":"PPSA01341","contentVersion":"01.007.000","localizedParameters":{"en-US":{"titleName":"Demon's Souls"}}}""");
            foreach (var kind in new[] { "hlx_fsr4", "hlx_dlss_e" })
            {
                KytyBridge.Save("PPSA01341", demonsEboot, new Dictionary<string, string> {
                    ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = kind, ["framegen"] = "fsr3", ["fg_mode"] = "off" });
                var taa = KytyBridge.Build(demonsEboot, "PPSA01341");
                Check(taa.Environment["KYTY_NATIVE_UPSCALER_BUILD"] == "1" && taa.Environment["KYTY_UPSCALER"] == kind &&
                      taa.Environment["KYTY_FRAMEGEN"] == "fsr3", "Demon's Souls TAA selects " + kind + " with native frame generation");
            }
            KytyBridge.Save("PPSA01341", demonsEboot, new Dictionary<string, string> {
                ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "hlx_fsr4", ["framegen"] = "off" });
            var taaOff = KytyBridge.Build(demonsEboot, "PPSA01341");
            Check(taaOff.Environment["KYTY_FRAMEGEN"] == "off", "Native frame generation Off is explicit when Helix is selected");
            KytyBridge.Save("PPSA01341", demonsEboot, new Dictionary<string, string> {
                ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["upscaler"] = "game", ["framegen"] = "fsr3" });
            var taaFg = KytyBridge.Build(demonsEboot, "PPSA01341");
            Check(taaFg.Environment["KYTY_UPSCALER"] == "game" && taaFg.Environment["KYTY_FRAMEGEN"] == "fsr3" &&
                  taaFg.Environment["KYTY_NATIVE_UPSCALER_BUILD"] == "1", "Demon's Souls native frame generation also works with Game TAA selected");
            var nativeSummary = ConsoleWindow.FrameGenerationSummary(new Dictionary<string, string> {
                ["fg_mode"] = "off", ["framegen"] = "fsr3" });
            Check(nativeSummary.Detail.Contains("FSR 3") && nativeSummary.Group == "Upscaling",
                "Dashboard shows native FSR 3 FG and opens its controls");
            var autoSummary = ConsoleWindow.FrameGenerationSummary(new Dictionary<string, string> {
                ["fg_mode"] = "off", ["framegen"] = "auto" });
            Check(autoSummary.Detail.StartsWith("Automatic") && autoSummary.Group == "Upscaling",
                "Dashboard shows Automatic native FG");
            var losslessSummary = ConsoleWindow.FrameGenerationSummary(new Dictionary<string, string> {
                ["fg_mode"] = "adaptive", ["framegen"] = "fsr3" });
            Check(losslessSummary.Detail.StartsWith("Lossless Scaling") && losslessSummary.Group == "Frame Generation",
                "Dashboard retains the selected Lossless Scaling controls");
            Check(UpscalerProfiles.Describe(null).StartsWith("Automatic", StringComparison.Ordinal), "Upscaling page explains automatic detection");
            var patch = Path.Combine(root, "cheats.json"); File.WriteAllText(patch, """{"id":"PPSA26344","version":"02.002.000","mods":[]}""");
            Check(KytyBridge.PatchMatchesGame(patch, eboot, game.TitleId), "Matching cheat title and version accepted");
            File.WriteAllText(patch, """{"id":"PPSA26344","version":"02.002.000","mods":[{"name":"Infinite Health","enabled":true,"memory":[{"offset":"0x100","on":"AA"}]}]}""", System.Text.Encoding.UTF8);
            var controls = new KytyCheatControls(game.TitleId, eboot, patch);
            var panel = (Avalonia.Controls.StackPanel)((Avalonia.Controls.ScrollViewer)controls.Tab.Content!).Content!;
            var toggle = panel.Children.OfType<Avalonia.Controls.CheckBox>().SingleOrDefault();
            Check(toggle is { IsChecked: true }, "Existing UTF-8 BOM cheat files populate the menu");
            toggle!.IsChecked = false;
            Check(controls.Save(out var cheatError), "BOM cheat selection saves: " + cheatError);
            using var savedCheats = JsonDocument.Parse(File.ReadAllBytes(patch));
            Check(!savedCheats.RootElement.GetProperty("mods")[0].GetProperty("enabled").GetBoolean() &&
                savedCheats.RootElement.GetProperty("mods")[0].GetProperty("memory")[0].GetProperty("on").GetString() == "AA",
                "Cheat toggle preserves patch instructions and writes readable UTF-8");
            var reopened = new KytyCheatControls(game.TitleId, eboot, patch);
            var reopenedPanel = (Avalonia.Controls.StackPanel)((Avalonia.Controls.ScrollViewer)reopened.Tab.Content!).Content!;
            Check(reopenedPanel.Children.OfType<Avalonia.Controls.CheckBox>().Single().IsChecked == false, "Saved cheat state reopens correctly");
            File.WriteAllText(patch, """{"id":"PPSA26344","version":"01.000.000","mods":[]}""");
            Check(!KytyBridge.PatchMatchesGame(patch, eboot, game.TitleId), "Wrong cheat version rejected");
            var xmlPatch = Path.Combine(root, "fixture.xml");
            File.WriteAllText(xmlPatch, """<Patch><TitleID><ID>PPSA26344</ID></TitleID><Metadata Name="Test" AppVer="02.002.000" AppElf="eboot.bin"><PatchList><Line Type="bytes" Address="0x400100" Value="90" /></PatchList></Metadata></Patch>""");
            Check(KytyBridge.PatchMatchesGame(xmlPatch, eboot, game.TitleId), "Matching XML patch accepted");
            File.WriteAllText(xmlPatch, """<Patch><TitleID><ID>PPSA00000</ID></TitleID><Metadata Name="Test" AppVer="02.002.000"/></Patch>""");
            Check(!KytyBridge.PatchMatchesGame(xmlPatch, eboot, game.TitleId), "Wrong XML title rejected");
            var menuPath=KytyBridge.ProfileFile(game.TitleId,eboot)+".menu.json";
            File.WriteAllText(menuPath, """{"upscaler":"hlx_dlss_e","framegen":"fsr3"}""");
            Check(KytyBridge.Load(game.TitleId,eboot)["upscaler"]=="hlx_dlss_e" && KytyBridge.Load(game.TitleId,eboot)["framegen"]=="fsr3", "In-game choices persist for the same game");
            KytyBridge.Save(game.TitleId,eboot,new Dictionary<string,string>{{"upscaler","game"},{"framegen","off"}});
            Check(!File.Exists(menuPath) && KytyBridge.Load(game.TitleId,eboot)["upscaler"]=="game", "Explicit launcher save supersedes menu choices");
            File.WriteAllText(menuPath, """{"upscaler":"game","framegen":"off"}""");
            Check(KytyBridge.LoadMenuOverrides(game.TitleId, eboot).Count == 2, "LoadMenuOverrides reports active PS-menu sidecar entries");
            KytyBridge.ClearMenuOverrides(game.TitleId, eboot, "framegen");
            Check(File.Exists(menuPath) && KytyBridge.LoadMenuOverrides(game.TitleId, eboot).Count == 1, "ClearMenuOverrides removes only requested key when another remains");
            KytyBridge.ClearMenuOverrides(game.TitleId, eboot, "upscaler");
            Check(!File.Exists(menuPath) && KytyBridge.LoadMenuOverrides(game.TitleId, eboot).Count == 0, "ClearMenuOverrides deletes empty .menu.json cleanly");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "fast", ["keymap"] = "Cross=Space\nCircle=B", ["extraArguments"] = "--test\nargument with spaces", ["KYTY_NATIVE_GPU_SKIP_PS"] = "0x208a8e100" });
            command = KytyBridge.Build(eboot, game.TitleId);
            Check(command.Arguments.Contains("argument with spaces") && command.Arguments.Count(a => a == "--keymap") == 2, "Custom arguments and controller mappings preserved without a shell");
            Check(!command.Environment.ContainsKey("KYTY_NATIVE_GPU_SKIP_PS"), "Demon's Souls shader skip never leaks to another title");
            GameArchiveVerification.Run(root, Check);
            GamepadVerification.Run(Check);
            AudioVerification.Run(Check);

            // Independent per-game graphics settings verification
            var gtaProfile = GameGraphicsSettings.FindProfile("PPSA38500", "01.002.001");
            var yoteiProfile = GameGraphicsSettings.FindProfile("PPSA26344", "02.002.000");
            var demonsProfile = GameGraphicsSettings.FindProfile("PPSA01341", "01.007.000");
            var astroProfile = GameGraphicsSettings.FindProfile("PPSA21567", "01.018.000");
            var wolverineProfile = GameGraphicsSettings.FindProfile("PPSA03671", "01.001.005");
            Check(gtaProfile is not null && yoteiProfile is not null && demonsProfile is not null &&
                  astroProfile is not null && wolverineProfile is not null,
                "All 5 target titles (including Marvel's Wolverine) have exact-version graphics settings profiles");
            Check(GameGraphicsSettings.FindProfile("PPSA38500", "01.000.000") is null &&
                  GameGraphicsSettings.FindProfile("PPSA03671", "01.000.000") is null &&
                  GameGraphicsSettings.FindProfile("PPSA00000", "01.000.000") is null,
                "Mismatched executable versions and unsupported titles expose no invented graphics settings");
            Check(!gtaProfile!.Categories.SequenceEqual(yoteiProfile!.Categories) &&
                  !demonsProfile!.Categories.SequenceEqual(astroProfile!.Categories) &&
                  !wolverineProfile!.Categories.SequenceEqual(astroProfile.Categories),
                "Each game keeps independent categories rather than a unified layout");
            Check(wolverineProfile!.Settings.Count == 13 &&
                  wolverineProfile.Settings.Any(s => s.Id == "bloom") &&
                  wolverineProfile.Settings.Any(s => s.Id == "rt_reflections") &&
                  wolverineProfile.Settings.Any(s => s.Id == "fidelity_fps_target"),
                "Marvel's Wolverine exposes all 13 verified live renderer settings");
            var wolvPatch = Path.Combine(root, "wolverine_cheats.json");
            File.WriteAllText(wolvPatch, """{"id":"PPSA03671","version":"01.001.005","mods":[{"name":"60 FPS (60 Hz) (zer0day)","enabled":true,"memory":[{"offset":"9B7C0C8","on":"00007042","off":"0000F041"}]}]}""");
            var wolvConflicts = GameGraphicsSettings.DetectConflicts(wolverineProfile, wolvPatch);
            Check(wolvConflicts.SettingConflicts.ContainsKey("fidelity_fps_target") &&
                  !wolvConflicts.SettingConflicts.ContainsKey("bloom"),
                "Marvel's Wolverine conflict detector flags 60 FPS cheat overlap on fidelity_fps_target (0x9b7c0c8)");
            Check(yoteiProfile.Settings.Single(s => s.Id == "ladder_preset").Choices!.Length == 5,
                "Ghost of Yotei exposes only verified safe ladder rows (0-15) and excludes rows 16-21");

            // Verified (Default) labeling & no guessed defaults
            var lodLockDef = gtaProfile.Settings.Single(s => s.Id == "lod_lock");
            var lodScaleDef = gtaProfile.Settings.Single(s => s.Id == "lod_scale");
            Check(GameGraphicsSettings.ResolveVerifiedOriginal(lodLockDef, null) == 0.0 &&
                  GameGraphicsSettings.FormatOptionLabel(lodLockDef, 0, 0.0) == "Off (Default)" &&
                  GameGraphicsSettings.FormatOptionLabel(lodLockDef, 1, 0.0) == "On",
                "Verified static original appends (Default) to the original option even when another option is selected");
            Check(GameGraphicsSettings.ResolveVerifiedOriginal(lodScaleDef, null) is null &&
                  GameGraphicsSettings.FormatSelectedValue(lodScaleDef, false, 0, null) == "Unchanged",
                "Mode-dependent settings never label guessed values as (Default) before verified runtime capture");

            // Runtime status sidecar & exact version enforcement
            var gtaCfg = GameGraphicsSettings.ConfigPath("PPSA38500", eboot);
            File.WriteAllText(GameGraphicsSettings.StatusPath(gtaCfg),
                """{"schema":"kyty-graphics-status-v1","title_id":"PPSA38500","version":"01.002.001","settings":{"lod_scale":{"original_known":true,"original_value":1.0,"original":"1.00x","effective_known":true,"effective":"0.80x","effective_value":0.8},"reflection_map_size":{"original_known":true,"original_value":0,"original":"Low (128)","effective_known":true,"effective":"High (256)","effective_value":1}}}""");
            var gtaStatus = GameGraphicsSettings.LoadRuntimeStatus(gtaProfile, gtaCfg);
            var reflDef = gtaProfile.Settings.Single(s => s.Id == "reflection_map_size");
            var reflOrig = GameGraphicsSettings.ResolveVerifiedOriginal(reflDef, gtaStatus);
            Check(reflOrig == 0.0 &&
                  GameGraphicsSettings.FormatOptionLabel(reflDef, 0, reflOrig) == "Low (128) (Default)" &&
                  GameGraphicsSettings.FormatOptionLabel(reflDef, 1, reflOrig) == "High (256)" &&
                  GameGraphicsSettings.ResolveVerifiedOriginal(lodScaleDef, gtaStatus) == 1.0,
                "Captured runtime originals label (Default) on the verified option and slider tick for the active mode");

            // Shared persistence, Restore Defaults, and Recover Last Known Working
            GameGraphicsSettings.SaveOverrides(gtaProfile, gtaCfg, new Dictionary<string, double> { ["lod_scale"] = 0.85, ["reflection_map_size"] = 1.0 }, updateLastWorkingIfMissing: true);
            var loadedGfx = GameGraphicsSettings.LoadOverrides(gtaProfile, gtaCfg);
            Check(Math.Abs(loadedGfx["lod_scale"] - 0.85) < 1e-3 && loadedGfx["reflection_map_size"] == 1.0,
                "Shared per-game .graphics.json persists overrides cleanly");
            GameGraphicsSettings.RestoreDefaults(gtaProfile, gtaCfg);
            Check(GameGraphicsSettings.LoadOverrides(gtaProfile, gtaCfg).Count == 0,
                "Restore Defaults clears overrides to restore verified original game values");
            Check(GameGraphicsSettings.TryRecoverLastWorking(gtaProfile, gtaCfg, out var recGfx, out _) &&
                  Math.Abs(recGfx["lod_scale"] - 0.85) < 1e-3,
                "Recover Last Known Working restores the last verified snapshot");

            // Conflict detection: PPSA38500 shared 0xa727e9 No Bloom / No lens flare + No Motion Blur
            var gtaPatch = Path.Combine(root, "PPSA38500_vipatch.json");
            File.WriteAllText(gtaPatch, """{"id":"PPSA38500","version":"01.002.001","source_base":"0x400000","mods":[{"name":"No Bloom","enabled":true,"memory":[{"offset":"0xe727e9","on":"9090"}]},{"name":"No lens flare","enabled":true,"memory":[{"offset":"0xe727e9","on":"9090"}]},{"name":"No Motion Blur","enabled":true,"memory":[{"offset":"0x3cec0ef","on":"9090"}]}]}""");
            var gtaConflicts = GameGraphicsSettings.DetectConflicts(gtaProfile, gtaPatch);
            Check(gtaConflicts.Summary.Contains("0xa727e9") &&
                  gtaConflicts.SettingConflicts.ContainsKey("motion_blur") &&
                  gtaConflicts.SettingConflicts.ContainsKey("motion_blur_scale"),
                "Conflict detector flags PPSA38500 shared 0xa727e9 No Bloom/No lens flare and No Motion Blur overlap");

            var gfxCmd = KytyBridge.Build(eboot, game.TitleId);
            Check(gfxCmd.Environment.TryGetValue("KYTYPS5_GRAPHICS_SETTINGS", out var gfxEnvPath) &&
                  gfxEnvPath == GameGraphicsSettings.ConfigPath(game.TitleId, eboot),
                "Launcher exports shared KYTYPS5_GRAPHICS_SETTINGS path per game");

            // Close-on-launch handoff verification (request + exit result round-trip)
            var handoffDir = Path.Combine(root, "handoff");
            LauncherHandoff.WriteRequest(handoffDir, new HandoffRequest
            {
                Exe = gfxCmd.Exe,
                Args = ["--game", eboot],
                Env = new Dictionary<string, string> { ["KYTY_TEST"] = "val with 'quotes' & spaces" },
                LogFile = Path.Combine(root, "logs", "session.log"),
                GameName = game.Name,
                TitleId = game.TitleId,
                Activity = "Mission 1",
            });
            using (var hdoc = JsonDocument.Parse(File.ReadAllBytes(LauncherHandoff.RequestPath(handoffDir))))
            {
                Check(hdoc.RootElement.GetProperty("exe").GetString() == gfxCmd.Exe &&
                      hdoc.RootElement.GetProperty("args")[1].GetString() == eboot &&
                      hdoc.RootElement.GetProperty("env").GetProperty("KYTY_TEST").GetString() == "val with 'quotes' & spaces",
                    "Close-on-launch handoff serializes command, args with spaces, and environment safely");
            }
            File.WriteAllText(LauncherHandoff.ResultPath(handoffDir),
                """{"exit_code":78,"game_name":"Test Game","title_id":"PPSA26344","activity":"Mission 1","log_file":"/tmp/test.log"}""");
            var consumed = LauncherHandoff.TryConsumeResult(handoffDir);
            Check(consumed is { ExitCode: 78, Activity: "Mission 1", LogFile: "/tmp/test.log" } &&
                  !File.Exists(LauncherHandoff.ResultPath(handoffDir)),
                "Close-on-launch handoff result is consumed once on GUI relaunch");

            // Per-game zswap shrinker setting, Auto title resolution, persistence, and status formatting
            Check(KytyBridge.Build(eboot, game.TitleId).Environment["KYTYPS5_ZSWAP_SHRINKER"] == "auto",
                "Zswap shrinker defaults to auto and exports KYTYPS5_ZSWAP_SHRINKER");
            foreach (var policy in new[] { "enabled", "disabled", "auto" })
            {
                KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream", ["zswap_shrinker"] = policy });
                var zcmd = KytyBridge.Build(eboot, game.TitleId);
                Check(zcmd.Environment["KYTYPS5_ZSWAP_SHRINKER"] == policy && KytyBridge.Load(game.TitleId, eboot)["zswap_shrinker"] == policy,
                    $"Per-game zswap shrinker policy '{policy}' persists and survives upstream filtering");
            }
            Check(ZswapShrinker.Resolve("auto", "PPSA26344") is { Desired: "Y", Provisional: false }, "Auto enables shrinker for Ghost of Yotei");
            Check(ZswapShrinker.Resolve("auto", "PPSA01341") is { Desired: "Y", Provisional: true } &&
                ZswapShrinker.Resolve("auto", "PPSA01342") is { Desired: "Y", Provisional: true }, "Auto enables shrinker (provisional) for Demon's Souls");
            Check(ZswapShrinker.Resolve("auto", "PPSA03671") is { Desired: "Y", Provisional: true }, "Auto enables shrinker (provisional) for Marvel's Wolverine");
            Check(ZswapShrinker.Resolve("auto", "PPSA38500") is { Desired: "N", Provisional: false }, "Auto disables shrinker for PPSA38500");
            Check(ZswapShrinker.Resolve("auto", "PPSA21567") is { Desired: "unchanged", Provisional: false }, "Auto leaves host policy unchanged for other titles");
            Check(ZswapShrinker.Resolve("enabled", "PPSA38500").Desired == "Y" && ZswapShrinker.Resolve("disabled", "PPSA26344").Desired == "N",
                "Explicit Enabled/Disabled overrides Auto per-title policy");
            var (unsupBadge, _) = ZswapShrinker.FormatUiStatus("auto", "PPSA26344",
                new ZswapShrinker.Status("unsupported_kernel", "?", "?", false, "helper_not_installed", false, "unsupported_kernel", 0, null, null));
            var (readyBadge, _) = ZswapShrinker.FormatUiStatus("auto", "PPSA26344",
                new ZswapShrinker.Status("ok", "Y", "N", true, "ready", true, "ok", 0, null, null));
            var (busyBadge, _) = ZswapShrinker.FormatUiStatus("auto", "PPSA38500",
                new ZswapShrinker.Status("ok", "Y", "Y", true, "ready", true, "ok", 1, "Y", "N"));
            Check(unsupBadge == "Unsupported kernel" && readyBadge == "Helper ready" && busyBadge == "Busy (conflict)",
                "Zswap UI status reports unsupported kernel, ready helper, and concurrent lease conflict");

            // Developer scheduling, VA batching, and memory-management controls
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream" });
            var devDefaults = KytyBridge.Build(eboot, game.TitleId).Environment;
            Check(!devDefaults.ContainsKey("KYTY_THREAD_LAYOUT") && !devDefaults.ContainsKey("KYTY_THREAD_RT") &&
                  !devDefaults.ContainsKey("KYTY_AMM_VA_BATCH") && !devDefaults.ContainsKey("KYTY_AMM_U1") &&
                  !devDefaults.ContainsKey("KYTY_AMM_DEMOTE") && !devDefaults.ContainsKey("KYTY_AMM_RESIDENT_PACK") &&
                  !devDefaults.ContainsKey("KYTY_NATIVE_GPU_KEPT_REMAP") && !devDefaults.ContainsKey("KYTY_VBLANK_LEAD_MS"),
                "Developer scheduling, memory, and vblank-lead controls leave defaults clean for automatic runtime/kernel detection");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string>
            {
                ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream",
                ["KYTY_THREAD_LAYOUT"] = "host",
                ["KYTY_THREAD_RT"] = "1",
                ["KYTY_AMM_VA_BATCH"] = "0",
                ["KYTY_AMM_U1"] = "1",
                ["KYTY_AMM_DEMOTE"] = "0",
                ["KYTY_AMM_RESIDENT_PACK"] = "0",
                ["KYTY_NATIVE_GPU_KEPT_REMAP"] = "1",
                ["KYTY_VBLANK_LEAD_MS"] = "6",
            });
            var devOverrides = KytyBridge.Build(eboot, game.TitleId).Environment;
            Check(devOverrides["KYTY_THREAD_LAYOUT"] == "host" && devOverrides["KYTY_THREAD_RT"] == "1" &&
                  devOverrides["KYTY_AMM_VA_BATCH"] == "0" && !devOverrides.ContainsKey("KYTY_AMM_U1") &&
                  devOverrides["KYTY_AMM_DEMOTE"] == "0" && devOverrides["KYTY_AMM_RESIDENT_PACK"] == "0" &&
                  devOverrides["KYTY_NATIVE_GPU_KEPT_REMAP"] == "1" && devOverrides["KYTY_VBLANK_LEAD_MS"] == "6",
                "Developer scheduling, VA batching, memory, and opt-in vblank-lead overrides persist and survive upstream filtering");
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string>());

            RuntimeTuningVerification.Run(root, previousBundle, Check);
            PerformanceVerification.Run(root, previousBundle, Check);
            UpdaterVerification.Run(root, testBundle, previousBundle, Check);
            HardwareCentreVerification.Run(root, Check);
            ArchiveConverterVerification.Run(root, Check);
            PatchAndRecoveryVerification.Run(root, Check);
            SaveAndProfileVerification.Run(root, Check);
            AutoTuneAndLabVerification.Run(root, Check);
            Console.WriteLine($"{passed} checks passed; {KytyBridge.Options.Count} native settings retained."); return 0;
        }
        catch (Exception e) { Console.Error.WriteLine(e); return 1; }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_PROFILE_ROOT", previous);
            Environment.SetEnvironmentVariable("KYTYPS5_CONFIG_ROOT", previousConfig);
            Environment.SetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT", previousBundle);
            Environment.SetEnvironmentVariable("XDG_CONFIG_HOME", previousXdg);
            Directory.Delete(root, true);
        }
    }
}
