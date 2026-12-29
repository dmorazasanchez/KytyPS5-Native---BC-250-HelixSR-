using System.Net;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace KytyPS5;

internal static class PatchAndRecoveryVerification
{
    public static void Run(string root, Action<bool, string> check)
    {
        var work = Path.Combine(root, "patch-rec-test");
        var gameDir = Path.Combine(work, "TestGame");
        Directory.CreateDirectory(Path.Combine(gameDir, "sce_sys"));
        var ebootPath = Path.Combine(gameDir, "eboot.bin");
        var ebootBytes = Encoding.UTF8.GetBytes("MOCK-PS5-EBOOT-BINARY-PAYLOAD-0123456789");
        File.WriteAllBytes(ebootPath, ebootBytes);
        var ebootSha = Convert.ToHexString(SHA256.HashData(ebootBytes)).ToLowerInvariant();
        File.WriteAllText(Path.Combine(gameDir, "sce_sys/param.json"),
            """{"titleId":"PPSA77777","contentVersion":"01.005.000","localizedParameters":{"en-US":{"titleName":"Patch Test Game"}}}""");
        var game = Game.Read(ebootPath);

        var prevPatchRoot = Environment.GetEnvironmentVariable("KYTYPS5_PATCH_ROOT");
        var prevSources = Environment.GetEnvironmentVariable("KYTYPS5_PATCH_SOURCES_OVERRIDE");
        var prevState = Environment.GetEnvironmentVariable("KYTYPS5_STATE_ROOT");
        var patchDir = Path.Combine(work, "patches");
        var stateDir = Path.Combine(work, "state");
        Environment.SetEnvironmentVariable("KYTYPS5_PATCH_ROOT", patchDir);
        Environment.SetEnvironmentVariable("KYTYPS5_STATE_ROOT", stateDir);

        try
        {
            // ---- 1. Patch Updater offline mock HTTP server ----
            using var listener = new HttpListener();
            var port = FindFreePort();
            var baseUrl = $"http://127.0.0.1:{port}/";
            listener.Prefixes.Add(baseUrl);
            listener.Start();

            var goodPatchJson = $$"""
            {
              "name": "Patch Test Game",
              "id": "PPSA77777",
              "version": "01.005.000",
              "process": "eboot.bin",
              "credits": ["TestAuthor"],
              "verified_executable_sha256": "{{ebootSha}}",
              "mods": [
                { "name": "60 FPS Unlock", "enabled": true, "memory": [{ "offset": "0x1000", "on": "9090", "off": "7502" }] },
                { "name": "Disable Chromatic Aberration", "enabled": true, "memory": [{ "offset": "0x2000", "on": "00", "off": "01" }] }
              ]
            }
            """;
            var wrongVerPatchJson = """
            {
              "name": "Patch Test Game",
              "id": "PPSA77777",
              "version": "01.000.000",
              "process": "eboot.bin",
              "mods": [{ "name": "Old Patch", "enabled": true, "memory": [{ "offset": "0x1000", "on": "90" }] }]
            }
            """;
            var badShaPatchJson = """
            {
              "name": "Patch Test Game",
              "id": "PPSA77777",
              "version": "01.005.000",
              "process": "eboot.bin",
              "verified_executable_sha256": "0000000000000000000000000000000000000000000000000000000000000000",
              "mods": [{ "name": "Wrong Exe Patch", "enabled": true, "memory": [{ "offset": "0x1000", "on": "90" }] }]
            }
            """;

            using var cts = new CancellationTokenSource();
            var serverTask = Task.Run(async () =>
            {
                while (!cts.IsCancellationRequested)
                {
                    HttpListenerContext ctx;
                    try { ctx = await listener.GetContextAsync(); }
                    catch { break; }
                    var path = ctx.Request.Url?.AbsolutePath ?? "";
                    var body = path switch
                    {
                        "/index.txt" => "PPSA77777_good.json\nPPSA77777_wrongver.json\nPPSA77777_badsha.json\nPPSA99999_other.json\n",
                        "/files/PPSA77777_good.json" => goodPatchJson,
                        "/files/PPSA77777_wrongver.json" => wrongVerPatchJson,
                        "/files/PPSA77777_badsha.json" => badShaPatchJson,
                        _ => null,
                    };
                    if (body is null) { ctx.Response.StatusCode = 404; ctx.Response.Close(); continue; }
                    var buf = Encoding.UTF8.GetBytes(body);
                    ctx.Response.ContentType = "text/plain; charset=utf-8";
                    ctx.Response.ContentLength64 = buf.Length;
                    await ctx.Response.OutputStream.WriteAsync(buf);
                    ctx.Response.Close();
                }
            });

            var sourcesJson = JsonSerializer.Serialize(new[]
            {
                new TrustedPatchSource("mock-trusted", "Mock Trusted Repo", baseUrl + "index.txt", baseUrl + "files/", "127.0.0.1"),
                new TrustedPatchSource("mock-untrusted", "Evil Redirect", "https://evil.example.invalid/index.txt", "https://evil.example.invalid/", "raw.githubusercontent.com"),
            });
            Environment.SetEnvironmentVariable("KYTYPS5_PATCH_SOURCES_OVERRIDE", sourcesJson);

            var (cands, errs) = PatchUpdater.CheckForGameAsync(game).GetAwaiter().GetResult();
            cts.Cancel();
            listener.Stop();
            try { serverTask.Wait(1000); } catch { }

            check(errs.Any(e => e.Contains("rejected untrusted URL", StringComparison.OrdinalIgnoreCase)),
                "Patch updater rejects URLs outside the reviewed host allowlist");
            check(cands.Count == 2 && cands.All(c => c.TitleId == "PPSA77777" && c.Version == "01.005.000"),
                "Patch updater filters out mismatched versions and other Title IDs");

            var badShaCand = cands.Single(c => c.FileName == "PPSA77777_badsha.json");
            var badPrev = PatchUpdater.BuildPreview(game, badShaCand);
            check(!badPrev.SafeToApply && badPrev.ExecutableSha256Status == "mismatch",
                "Patch updater blocks patches whose declared eboot.bin SHA-256 mismatches");

            // Seed an existing local patch with user's custom toggle (60 FPS = true) + custom local mod
            Directory.CreateDirectory(patchDir);
            var existingTarget = Path.Combine(patchDir, "PPSA77777_01.005.000.json");
            File.WriteAllText(existingTarget, """
            {
              "id": "PPSA77777",
              "version": "01.005.000",
              "process": "eboot.bin",
              "mods": [
                { "name": "60 FPS Unlock", "enabled": true, "memory": [{ "offset": "0x1000", "on": "9090" }] },
                { "name": "My Local Mod", "enabled": true, "memory": [{ "offset": "0x3000", "on": "CC" }] }
              ]
            }
            """);

            var goodCand = cands.Single(c => c.FileName == "PPSA77777_good.json");
            var goodPrev = PatchUpdater.BuildPreview(game, goodCand);
            check(goodPrev.SafeToApply && goodPrev.ExecutableSha256Status == "verified" &&
                  goodPrev.NewMods.Contains("Disable Chromatic Aberration") &&
                  goodPrev.UpdatedMods.Contains("60 FPS Unlock") &&
                  goodPrev.PreservedUserMods.Contains("My Local Mod"),
                "Patch preview verifies eboot.bin SHA-256 and classifies new, updated, and user custom mods");

            var applied = PatchUpdater.ApplyUpdate(game, goodCand, enableNewMods: false);
            check(applied.Ok && applied.BackupPath is not null && File.Exists(applied.BackupPath) &&
                  applied.TotalMods == 3 && applied.PreservedEnabledCount == 2,
                "Patch update creates rollback backup, preserves user toggles/custom mods, and keeps new mods disabled");

            using (var doc = JsonDocument.Parse(File.ReadAllText(applied.TargetPath)))
            {
                var mods = doc.RootElement.GetProperty("mods").EnumerateArray().ToList();
                var fpsOn = mods.Single(m => m.GetProperty("name").GetString() == "60 FPS Unlock").GetProperty("enabled").GetBoolean();
                var caOn = mods.Single(m => m.GetProperty("name").GetString() == "Disable Chromatic Aberration").GetProperty("enabled").GetBoolean();
                var hasProv = doc.RootElement.TryGetProperty("_provenance", out var prov) &&
                              prov.GetProperty("patch_sha256").GetString() == goodCand.PatchSha256;
                check(fpsOn && !caOn && hasProv,
                    "Applied patch keeps user-enabled mod On, newly added mod Off, and records SHA-256 provenance");
            }

            var (rbOk, _) = PatchUpdater.RollbackPatch(applied.BackupPath!, game.TitleId, game.Version);
            check(rbOk && !File.ReadAllText(applied.TargetPath).Contains("Disable Chromatic Aberration", StringComparison.Ordinal),
                "Patch rollback atomically restores the previous patch backup");

            // ---- 2. Crash Diagnosis & Safe Recovery ----
            var logOom = Path.Combine(work, "oom.log");
            File.WriteAllText(logOom, "startup ok\n[hlx] {\"event\":\"hlx_failed\",\"available_mib\":42}\nCannot allocate memory\n");
            var dOom = CrashDiagnostics.Analyze(137, logOom);
            check(dOom.Category == "oom" && dOom.RecommendSafeLaunch && dOom.EvidenceLines.Count >= 2,
                "Crash diagnostics identifies OOM exit 137 with concrete matched log evidence");

            var logGpu = Path.Combine(work, "gpu.log");
            var faultFile = Path.Combine(work, "gpu-fault.txt");
            File.WriteAllText(logGpu, "native watch: GPU page fault fault 0x20001000 status 0x0 (VMID 8)\n");
            File.WriteAllText(faultFile, "trigger: VmFault\nexit: 70\n");
            var dGpu = CrashDiagnostics.Analyze(70, logGpu, gpuFaultPath: faultFile);
            check(dGpu.Category == "gpu_fault" && dGpu.EvidenceLines.Any(l => l.Contains("VMID 8", StringComparison.Ordinal)),
                "Crash diagnostics identifies GPU watchdog VM fault (exit 70) and cites gpu-fault.txt evidence");

            var logKfd = Path.Combine(work, "kfd.log");
            File.WriteAllText(logKfd, "GemBacking: live VM flush failed: timed out\nKfdQueue: CREATE_QUEUE failed\n");
            check(CrashDiagnostics.Analyze(1, logKfd).Category == "kfd_error",
                "Crash diagnostics identifies KFD queue / live VM flush errors");

            var logHlx = Path.Combine(work, "hlx.log");
            File.WriteAllText(logHlx, "HLX: runtime paths not configured\n");
            check(CrashDiagnostics.Analyze(1, logHlx).Category == "helix_init",
                "Crash diagnostics identifies HelixSR initialization failures");

            var logPath = Path.Combine(work, "path.log");
            File.WriteAllText(logPath, "Archive does not contain eboot.bin\n");
            check(CrashDiagnostics.Analyze(65, logPath).Category == "missing_path",
                "Crash diagnostics identifies missing path / damaged archive (exit 65)");

            var logGuest65 = Path.Combine(work, "guest65.log");
            File.WriteAllText(logGuest65, "Unresolved import stub called: yu17wG8L5FI[libkernel_v1][libkernel_v1.1][Func]\n--- Guest fault context ---\nUnhandled host exception: type=1 code=11\n");
            var dGuest65 = CrashDiagnostics.Analyze(65, logGuest65);
            check(dGuest65.Category == "host_exception" && dGuest65.RecommendSafeLaunch,
                "Crash diagnostics classifies exit 65 guest fault/unresolved import as host_exception rather than missing_path");

            // Safe Launch leaves saved profile untouched while stripping patches/FG/upscaler
            KytyBridge.Save(game.TitleId, ebootPath, new Dictionary<string, string>
            {
                ["upscaler"] = "hlx_dlss_e",
                ["framegen"] = "fsr3",
                ["patch"] = applied.TargetPath,
                ["KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP"] = "1",
                ["KYTY_FLIP_RATE"] = "0",
            });
            var snapPath = CrashDiagnostics.SnapshotProfile(game.TitleId, ebootPath);
            var safeCmd = CrashDiagnostics.BuildSafeLaunchCommand(game);
            check(safeCmd.Environment["KYTY_UPSCALER"] == "game" &&
                  safeCmd.Environment["KYTY_FRAMEGEN"] == "off" &&
                  safeCmd.Environment["KYTYPS5_SAFE_LAUNCH"] == "1" &&
                  !safeCmd.Arguments.Contains("--game-patch") &&
                  !safeCmd.Environment.ContainsKey("KYTYPS5_GRAPHICS_SETTINGS") &&
                  !safeCmd.Environment.ContainsKey("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP") &&
                  !safeCmd.Environment.ContainsKey("KYTY_FLIP_RATE") &&
                  KytyBridge.Load(game.TitleId, ebootPath)["upscaler"] == "hlx_dlss_e",
                "Per-game Safe Launch isolates clean single-shot overrides without altering saved profile");

            // Profile rollback restores pre-edit snapshot
            KytyBridge.Save(game.TitleId, ebootPath, new Dictionary<string, string> { ["upscaler"] = "game" });
            var (profRbOk, _) = CrashDiagnostics.RollbackLastProfile(game.TitleId, ebootPath);
            check(snapPath is not null && profRbOk && KytyBridge.Load(game.TitleId, ebootPath)["upscaler"] == "hlx_dlss_e",
                "Per-game profile rollback restores snapshotted profile cleanly");

            // Opt-in redacted local report strips home dir and game archive paths
            var logSensitive = Path.Combine(work, "sensitive.log");
            var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile, Environment.SpecialFolderOption.DoNotVerify);
            if (string.IsNullOrEmpty(home)) home = Environment.GetEnvironmentVariable("HOME") ?? "/home/testuser";
            File.WriteAllText(logSensitive, $"Loading {home}/Games/SecretTitle.lz4!/PPSA77777\nnative watch: GfxStall\n");
            var reportFile = CrashDiagnostics.ExportRedactedReport(game, dGpu, logSensitive);
            var reportContent = File.ReadAllText(reportFile);
            check(File.Exists(reportFile) &&
                  !reportContent.Contains(home, StringComparison.Ordinal) &&
                  !reportContent.Contains("SecretTitle.lz4", StringComparison.Ordinal) &&
                  reportContent.Contains("<HOME>", StringComparison.Ordinal) &&
                  reportContent.Contains("<GAME-ARCHIVE>", StringComparison.Ordinal),
                "Opt-in local crash report redacts home paths and game archive paths cleanly");
        }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_PATCH_ROOT", prevPatchRoot);
            Environment.SetEnvironmentVariable("KYTYPS5_PATCH_SOURCES_OVERRIDE", prevSources);
            Environment.SetEnvironmentVariable("KYTYPS5_STATE_ROOT", prevState);
        }
    }

    private static int FindFreePort()
    {
        using var listener = new System.Net.Sockets.TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        var port = ((IPEndPoint)listener.LocalEndpoint).Port;
        listener.Stop();
        return port;
    }
}
