using System.Text.Json;

namespace KytyPS5;

internal static class UpdaterVerification
{
    public static void Run(string root, string testBundle, string? previousBundle, Action<bool, string> check)
    {
        // 1. UpdatePreferences defaults & round-trip persistence
        var defaults = new Preferences();
        check(defaults.Updates.CheckOnStartup &&
              !defaults.Updates.AutoApplyKytyUpdates &&
              !defaults.Updates.AutoUpdateHelixFsr4 &&
              !defaults.Updates.IncludePrereleases &&
              defaults.Updates.HelixDlssVulkan,
            "Auto-update preferences use safe defaults (startup check + Vulkan DLSS on, auto-apply opt-in)");

        defaults.Updates.AutoApplyKytyUpdates = true;
        defaults.Updates.AutoUpdateHelixFsr4 = true;
        defaults.Updates.IncludePrereleases = true;
        defaults.Updates.HelixDlssVulkan = false;
        defaults.Save();
        var reloaded = Preferences.Load();
        check(reloaded.Updates.CheckOnStartup &&
              reloaded.Updates.AutoApplyKytyUpdates &&
              reloaded.Updates.AutoUpdateHelixFsr4 &&
              reloaded.Updates.IncludePrereleases &&
              !reloaded.Updates.HelixDlssVulkan,
            "Auto-update preferences round-trip cleanly through preferences.json");

        // 2. LauncherHandoff relaunch serialization
        var relaunchDir = Path.Combine(root, "relaunch-handoff");
        var fakeTarget = Path.Combine(root, "KytyPS5-0.1.2-x86_64.AppImage");
        LauncherHandoff.WriteRelaunchRequest(relaunchDir, fakeTarget);
        using (var rdoc = JsonDocument.Parse(File.ReadAllBytes(LauncherHandoff.RequestPath(relaunchDir))))
        {
            check(rdoc.RootElement.GetProperty("action").GetString() == "relaunch" &&
                  rdoc.RootElement.GetProperty("target").GetString() == fakeTarget,
                "AppRun handoff serializes atomic relaunch requests after self-update");
        }

        // 3. Size formatting (invariant culture, no literal format specifiers)
        check(UpdateService.FormatSize(0) == "0 B" &&
              UpdateService.FormatSize(512) == "512 B" &&
              UpdateService.FormatSize(1536) == "1.5 KiB" &&
              UpdateService.FormatSize(2621440) == "2.5 MiB" &&
              UpdateService.FormatSize(1610612736) == "1.50 GiB",
            "Updater size formatter renders B, KiB, MiB, and GiB accurately");

        // 4. Streaming JSONL event parser
        var ev1 = UpdateService.ParseEventLine(
            """{"event":"stage","stage":"download","percent":42.5,"message":"Downloading KytyPS5"}""",
            out var r1);
        check(ev1 is { Event: "stage", Stage: "download", Percent: 42.5, Message: "Downloading KytyPS5" } && r1 is null,
            "Updater event parser decodes stage events");

        var ev2 = UpdateService.ParseEventLine(
            """{"event":"progress","stage":"download","percent":50.0,"downloaded":1048576,"total":2097152,"message":"1.0 / 2.0 MiB"}""",
            out var r2);
        check(ev2 is { Event: "progress", Downloaded: 1048576, Total: 2097152 } && r2 is null,
            "Updater event parser decodes byte progress events");

        var ev3 = UpdateService.ParseEventLine("plain log line", out var r3);
        check(ev3 is { Event: "log", Line: "plain log line" } && r3 is null,
            "Updater event parser safely preserves non-JSON log lines");

        var ev4 = UpdateService.ParseEventLine(
            """{"event":"result","ok":true,"data":{"updated":true,"new_version":"0.1.2"}}""",
            out var r4);
        check(ev4 is null && r4 is { Ok: true, Error: null } &&
              r4.Data?.GetProperty("new_version").GetString() == "0.1.2",
            "Updater event parser decodes final result payload");

        // 5. Status & check payload parsing
        using (var sdoc = JsonDocument.Parse("""
        {
          "kyty": {
            "version": "0.1.1",
            "mode": "appimage_symlink",
            "appimage_path": "/tmp/KytyPS5-current.AppImage",
            "appimage_target": "/tmp/KytyPS5-0.1.1-x86_64.AppImage",
            "writable": true,
            "rollback_available": true,
            "rollback_version": "0.1.0",
            "repo": "dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-"
          },
          "helix": {
            "repo": "lonewolf0622/HelixSR",
            "installed_version": "3.4.1",
            "fsr4_installed": true,
            "fsr4_dx12_size": 1024,
            "fsr4_vk_size": 2048,
            "dlss_installed": true,
            "dlss_size": 212000000,
            "dlss_shaders": 398,
            "dlss_vulkan": true,
            "dlss_version": "3.4.1",
            "dlss_rollback_available": false,
            "build_cache_present": true
          },
          "proton": {
            "registered": true,
            "path": "/opt/proton/files/bin/wine",
            "version": "wine-11.0",
            "candidates": [
              {"name": "proton-cachyos", "path": "/opt/proton/files/bin/wine", "version": "wine-11.0", "compatible": true}
            ]
          },
          "helix_tools": {
            "python_numpy": "/usr/bin/python3",
            "dxc_win": "/tmp/dxc.exe",
            "dxc_vk": "/tmp/dxc",
            "local_releases": [
              {"tag": "v3.4.1", "path": "/tmp/HelixSR-3.4.1", "has_fsr4": true, "has_dlss": true, "dlss_vulkan": true}
            ]
          },
          "last_check": {
            "checked_at": "2026-12-07T18:00:00Z",
            "include_prereleases": false,
            "kyty": {
              "current_version": "0.1.1",
              "latest_version": "0.1.2",
              "tag": "v0.1.2",
              "name": "KytyPS5 v0.1.2",
              "prerelease": false,
              "published_at": "2026-12-07T17:00:00Z",
              "html_url": "https://github.com/dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-/releases/tag/v0.1.2",
              "notes": "Auto-update GUI + upstream fixes",
              "update_available": true,
              "asset_name": "KytyPS5-0.1.2-x86_64.AppImage",
              "asset_size": 524288000,
              "asset_sha256": "abcd1234",
              "error": null
            },
            "helix": {
              "installed_version": "3.4.1",
              "latest_version": "3.4.2",
              "tag": "v3.4.2",
              "name": "HelixSR v3.4.2",
              "prerelease": false,
              "published_at": "2026-12-07T16:00:00Z",
              "html_url": "https://github.com/lonewolf0622/HelixSR/releases/tag/v3.4.2",
              "notes": "Improved Model E",
              "update_available": true,
              "dlss_update_available": true,
              "asset_name": "HelixSR-3.4.2.zip",
              "asset_size": 1234567,
              "asset_sha256": "ef567890",
              "error": null
            },
            "errors": []
          }
        }
        """))
        {
            var st = UpdateService.ParseStatus(sdoc.RootElement);
            check(st.Kyty.Version == "0.1.1" && st.Kyty.Mode == "appimage_symlink" && st.Kyty.RollbackAvailable &&
                  st.Helix.Fsr4Installed && st.Helix.DlssInstalled && st.Helix.DlssVulkan && st.Helix.DlssShaders == 398 &&
                  st.Proton.Registered && st.Proton.Candidates.Count == 1 &&
                  st.Tools.LocalReleases.Count == 1 &&
                  !st.Qssr.Installed &&
                  st.LastCheck is { Kyty.UpdateAvailable: true, Helix.UpdateAvailable: true, Helix.DlssUpdateAvailable: true },
                "Updater status and release check JSON schemas deserialize completely");
        }
        using (var qdoc = JsonDocument.Parse("""
        {
          "kyty": {"version": "0.2.0", "mode": "directory", "writable": false, "rollback_available": false, "repo": "test/repo"},
          "helix": {"repo": "lonewolf0622/HelixSR", "fsr4_installed": false, "dlss_installed": false, "dlss_shaders": 0, "dlss_vulkan": false, "dlss_rollback_available": false, "build_cache_present": false},
          "proton": {"registered": false, "candidates": []},
          "helix_tools": {"local_releases": []},
          "qssr": {"installed": true, "path": "/tmp/qssr/libScePsmlMfsr2b.prx", "size": 6500000, "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "default_weight_set": "r44_eoie_3d_2p_171", "source_game": "Control Resonant (PPSA34547)"}
        }
        """))
        {
            var qst = UpdateService.ParseStatus(qdoc.RootElement);
            check(qst.Qssr.Installed && qst.Qssr.Size == 6500000 && qst.Qssr.DefaultWeightSet == "r44_eoie_3d_2p_171",
                "Updater status schema deserializes user-supplied QSSR PRX state");
        }

        // 6. Live C# -> Python updater.py --json status round-trip in isolated config dir
        var prevScript = Environment.GetEnvironmentVariable("KYTYPS5_UPDATER_SCRIPT");
        try
        {
            if (previousBundle is not null)
            {
                var candidate = Path.Combine(previousBundle, "updater.py");
                if (File.Exists(candidate))
                    Environment.SetEnvironmentVariable("KYTYPS5_UPDATER_SCRIPT", candidate);
            }
            var resolved = UpdateService.ResolveScriptPath();
            check(resolved is not null && File.Exists(resolved), "UpdateService resolves packaged updater.py backend");
            var liveStatus = UpdateService.GetStatusAsync().GetAwaiter().GetResult();
            check(liveStatus.Kyty.Version.Length > 0 &&
                  liveStatus.Kyty.Repo.Contains("KytyPS5-Native", StringComparison.Ordinal) &&
                  liveStatus.Helix.Repo == "lonewolf0622/HelixSR",
                "Live C# UpdateService invokes updater.py --json status and parses response");
        }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_UPDATER_SCRIPT", prevScript);
        }

        // 7. Nested "env" support in title-defaults (SAROS PPSA07631.json) & no leakage to other titles
        var sarosDir = Path.Combine(root, "SAROS");
        Directory.CreateDirectory(Path.Combine(sarosDir, "sce_sys"));
        var sarosEboot = Path.Combine(sarosDir, "eboot.bin");
        File.WriteAllText(sarosEboot, "fixture");
        File.WriteAllText(Path.Combine(sarosDir, "sce_sys", "param.json"),
            """{"titleId":"PPSA07631","contentVersion":"01.000.000","localizedParameters":{"en-US":{"titleName":"SAROS"}}}""");
        var tdDir = Path.Combine(testBundle, "title-defaults");
        Directory.CreateDirectory(tdDir);
        var sarosDefaults = Path.Combine(tdDir, "PPSA07631.json");
        File.WriteAllText(sarosDefaults, """
        {
          "title": "SAROS",
          "env": {
            "KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP": "3",
            "KYTY_NATIVE_GPU_ATOMIC_ALIGN": "auto"
          }
        }
        """);
        try
        {
            KytyBridge.Save("PPSA07631", sarosEboot, new Dictionary<string, string> { ["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream" });
            var sarosCmd = KytyBridge.Build(sarosEboot, "PPSA07631");
            check(sarosCmd.Environment.GetValueOrDefault("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP") == "3" &&
                  sarosCmd.Environment.GetValueOrDefault("KYTY_NATIVE_GPU_ATOMIC_ALIGN") == "auto",
                "SAROS title-defaults nested env forwards opt-in KFD map flush & atomic align even in upstream mode");

            var otherDir = Path.Combine(root, "OtherGame");
            Directory.CreateDirectory(Path.Combine(otherDir, "sce_sys"));
            var otherEboot = Path.Combine(otherDir, "eboot.bin");
            File.WriteAllText(otherEboot, "fixture");
            var otherCmd = KytyBridge.Build(otherEboot, "PPSA99999");
            check(!otherCmd.Environment.ContainsKey("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP") &&
                  !otherCmd.Environment.ContainsKey("KYTY_NATIVE_GPU_ATOMIC_ALIGN"),
                "Opt-in KFD map flush and atomic align never leak to other titles");

            var slicing = new Dictionary<string, string>
            {
                ["KYTY_NATIVE_GPU_STREAM_SLICE_DW"] = "20480",
                ["KYTY_NATIVE_GPU_STREAM_SLICE_WORK"] = "240",
                ["KYTY_NATIVE_GPU_STREAM_SLICE_MS10"] = "40",
                ["KYTY_NATIVE_GPU_STREAM_YIELD"] = "1",
                ["KYTY_NATIVE_GPU_CTX_PRIORITY"] = "very_low",
            };
            check(slicing.Keys.All(key => !otherCmd.Environment.ContainsKey(key)),
                "Per-game stream controls are unset until selected");
            KytyBridge.Save("PPSA99999", otherEboot, slicing);
            var streamCmd = KytyBridge.Build(otherEboot, "PPSA99999");
            check(slicing.All(option => streamCmd.Environment.GetValueOrDefault(option.Key) == option.Value),
                "Per-game stream controls forward validated choices");
            KytyBridge.Save("PPSA99999", otherEboot, slicing.ToDictionary(option => option.Key, _ => "invalid"));
            var badStreamCmd = KytyBridge.Build(otherEboot, "PPSA99999");
            check(slicing.Keys.All(key => !badStreamCmd.Environment.ContainsKey(key)),
                "Per-game stream controls discard invalid values");
        }
        finally
        {
            if (File.Exists(sarosDefaults)) File.Delete(sarosDefaults);
        }
    }
}
