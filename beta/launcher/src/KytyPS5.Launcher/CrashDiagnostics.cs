using System.Globalization;
using System.Text;
using System.Text.RegularExpressions;

namespace KytyPS5;

internal sealed record CrashDiagnosis(
    string Category,      // "gpu_fault" | "kfd_error" | "oom" | "helix_init" | "missing_path" | "backend_mismatch" | "host_exception" | "unknown"
    string Title,
    string Summary,
    int ExitCode,
    List<string> EvidenceLines,
    List<string> Suggestions,
    bool RecommendSafeLaunch);

internal static class CrashDiagnostics
{
    public static string StateRoot =>
        Environment.GetEnvironmentVariable("KYTYPS5_STATE_ROOT")
        ?? Path.Combine(
            Environment.GetEnvironmentVariable("XDG_STATE_HOME")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "state"),
            "KytyPS5-Beta");

    public static string ProfileBackupDir =>
        Path.Combine(Path.GetDirectoryName(KytyBridge.ProfileFile("PPSA00000", "/tmp/eboot.bin")) ?? Preferences.Root, ".backups");

    public static CrashDiagnosis Analyze(
        int exitCode,
        string? sessionLogPath,
        string? gpuFaultPath = null,
        string? hlxLogPath = null)
    {
        var lines = new List<string>();
        ReadTailLines(sessionLogPath, 400, lines);

        var defaultFault = gpuFaultPath
            ?? Path.Combine(
                Environment.GetEnvironmentVariable("XDG_DATA_HOME")
                    ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share"),
                "KytyPS5-Native", "data", "gpu-fault.txt");
        if (File.Exists(defaultFault) && sessionLogPath is not null && File.Exists(sessionLogPath))
        {
            // Only attach gpu-fault.txt if written near or after this session log
            var delta = Math.Abs((File.GetLastWriteTimeUtc(defaultFault) - File.GetLastWriteTimeUtc(sessionLogPath)).TotalMinutes);
            if (delta <= 5.0 || gpuFaultPath is not null)
                ReadTailLines(defaultFault, 40, lines, "[gpu-fault.txt] ");
        }
        else if (gpuFaultPath is not null && File.Exists(gpuFaultPath))
        {
            ReadTailLines(gpuFaultPath, 40, lines, "[gpu-fault.txt] ");
        }

        if (hlxLogPath is not null && File.Exists(hlxLogPath))
            ReadTailLines(hlxLogPath, 80, lines, "[hlx] ");

        List<string> MatchAll(params string[] regexes)
        {
            var matched = new List<string>();
            foreach (var line in lines)
            {
                if (regexes.Any(r => Regex.IsMatch(line, r, RegexOptions.IgnoreCase)))
                {
                    matched.Add(line.Trim());
                    if (matched.Count >= 8) break;
                }
            }
            return matched;
        }

        // 1. Out of memory (exit 137 / ENOMEM / HLX OOM)
        var oomEv = MatchAll(
            @"ran out of memory",
            @"Cannot allocate memory",
            @"hlx_failed.*available_mib",
            @"Frame generation.*waits for memory",
            @"zswap\.shrinker_enabled=N",
            @"Out of memory|Killed process");
        if (exitCode == 137 || oomEv.Count > 0)
        {
            if (exitCode == 137) oomEv.Insert(0, "Process terminated by SIGKILL (exit code 137 — typical kernel OOM killer exit).");
            return new CrashDiagnosis(
                "oom",
                "Out of memory (OOM) or memory pressure",
                "Evidence indicates the session exhausted available memory or was stopped by the kernel OOM killer on the 16 GiB BC-250.",
                exitCode,
                oomEv,
                [
                    "Try Safe Launch (temporarily disables HelixSR & FSR 3 Frame Generation to free ~300–500 MiB RAM).",
                    "Open Hardware Centre → Doctor and confirm MGLRU min_ttl_ms=0 (bc250-fixes) so kswapd does not OOM-kill early.",
                    "Check per-game Zswap Shrinker setting (Auto/Enabled) in Settings → Developer.",
                ],
                RecommendSafeLaunch: true);
        }

        // 2. GPU page fault / watchdog hang (exit 70)
        var gpuEv = MatchAll(
            @"native watch:\s*(GPU page fault|GfxStall|StreamStall|VmFault|Reset)",
            @"fault 0x[0-9a-f]+",
            @"WATCHDOG:.*in stage",
            @"trigger:\s*(GfxStall|VmFault|Reset)");
        if (exitCode == 70 || gpuEv.Count > 0)
        {
            if (exitCode == 70 && gpuEv.Count == 0)
                gpuEv.Add("Native GPU watchdog exited with code 70.");
            return new CrashDiagnosis(
                "gpu_fault",
                "GPU watchdog or VM page fault (exit 70)",
                "The native BC-250 GPU watchdog caught a GPU stall, reset, or VM page fault.",
                exitCode,
                gpuEv,
                [
                    "Try Safe Launch (runs without cheats, graphics overrides, or upscaler/FG) to test whether a patch or override triggered the fault.",
                    "In Hardware Centre → Doctor, verify vm.compact_unevictable_allowed=0 (prevents KFD queue eviction stalls on mlock2 ranges).",
                    "If you recently changed per-game Graphics or Developer settings, use Roll back last profile.",
                ],
                RecommendSafeLaunch: true);
        }

        // 3. KFD queue / live VM flush / GEM_VA failure
        var kfdEv = MatchAll(
            @"KFD (allocation|memory unavailable|SET_MEMORY_POLICY|TLB flush|submission aborted)",
            @"KfdQueue:\s*CREATE_QUEUE failed",
            @"live VM flush failed",
            @"GEM_VA2? .*failed");
        if (kfdEv.Count > 0)
        {
            return new CrashDiagnosis(
                "kfd_error",
                "AMDGPU / KFD mapping or queue error",
                "The kernel KFD/GEM_VA layer reported a queue creation, memory mapping, or TLB flush failure.",
                exitCode,
                kfdEv,
                [
                    "Check Hardware Centre → Doctor for /dev/kfd permissions, RLIMIT_MEMLOCK, and vm.compact_unevictable_allowed=0.",
                    "Try Safe Launch or roll back any custom Developer memory/VA overrides.",
                ],
                RecommendSafeLaunch: true);
        }

        // 4. HelixSR / Proton initialization failure
        var hlxEv = MatchAll(
            @"HLX:\s*runtime paths not configured",
            @"could not start.*hlx_server",
            @"To enable HLX,",
            @"hlx_startup.*""ok"":0",
            @"helixsr\.dll.*missing|Proton.*not found");
        if (hlxEv.Count > 0)
        {
            return new CrashDiagnosis(
                "helix_init",
                "HelixSR upscaler initialization issue",
                "HelixSR could not initialize its Proton 11 / HLX helper or required DLLs.",
                exitCode,
                hlxEv,
                [
                    "Open Settings → Updates & HelixSR to register Proton Wine 11 and install HLX FSR 4 or build HLX DLSS with --vulkan.",
                    "Use Safe Launch to play immediately with the game's built-in upscaler.",
                ],
                RecommendSafeLaunch: true);
        }

        // 5. Unhandled host/guest CPU exception or fatal core EXIT (_Exit(321) -> exit code 65)
        // Must run BEFORE missing_path because Kyty's Common::DbgReport exits 321 (masked to 65).
        var segEv = MatchAll(
            @"Unhandled host exception",
            @"--- Guest fault context ---",
            @"Unresolved import stub called:",
            @"SIGSEGV|SIGBUS|SIGILL");
        if (exitCode is 139 or 135 or 132 || segEv.Count > 0)
        {
            if (segEv.Count == 0) segEv.Add($"Process terminated with signal exit code {exitCode}.");
            return new CrashDiagnosis(
                "host_exception",
                "Unhandled host/guest exception or core abort",
                "The emulator caught a guest/host fault or aborted on a fatal error (Kyty fatal exits map to code 65).",
                exitCode,
                segEv,
                [
                    "Confirm you are running the consolidated 0.1.2 backend (older compatibility/legacy backends lack newer libkernel symbols such as yu17wG8L5FI).",
                    "Try Safe Launch (disables cheats/patches and graphics memory overrides) to isolate whether a patch offset caused the crash.",
                    "Verify that any enabled cheat patch matches the exact game Title ID and contentVersion.",
                ],
                RecommendSafeLaunch: true);
        }

        // 6. Missing path or damaged archive (exit 65 from selector archive check / 127 missing binary)
        var pathEv = MatchAll(
            @"missing executable",
            @"Archive does not contain eboot\.bin",
            @"must point to an existing directory",
            @"Unreadable game archive|Damaged archive",
            @"No such file or directory");
        if (exitCode is 65 or 127 || pathEv.Count > 0)
        {
            if (pathEv.Count == 0) pathEv.Add($"Session exited with code {exitCode} (missing path, unreadable archive, or loading abort).");
            return new CrashDiagnosis(
                "missing_path",
                "Missing file or unreadable game archive",
                "The runtime could not locate the game executable/archive or encountered an unreadable archive block.",
                exitCode,
                pathEv,
                [
                    "Confirm the game folder or .zar/.lz4 archive is still mounted and readable.",
                    "Use Archive Converter to re-verify archive integrity (SHA-256 & block decode).",
                ],
                RecommendSafeLaunch: false);
        }

        // 7. Backend / feature mismatch (exit 78)
        if (exitCode == 78)
        {
            var beEv = MatchAll(@"KYL4|activity|reference|exit 78");
            if (beEv.Count == 0) beEv.Add("Runtime selector returned exit code 78 (backend capability mismatch).");
            return new CrashDiagnosis(
                "backend_mismatch",
                "Selected backend does not support this feature",
                "The selected legacy/reference backend does not support KYL4 archives or PS5 activity launches.",
                exitCode,
                beEv,
                [
                    "Switch the game back to the Consolidated BC-250 native backend in Settings → Performance Profiles.",
                ],
                RecommendSafeLaunch: false);
        }

        var fallbackEv = lines.TakeLast(6).Select(l => l.Trim()).Where(l => l.Length > 0).ToList();
        if (fallbackEv.Count == 0) fallbackEv.Add($"Process exited with code {exitCode}; no matching error signatures found in session log.");
        return new CrashDiagnosis(
            "unknown",
            $"Session ended with exit code {exitCode}",
            "No known fatal signature matched the session log. Review the captured tail lines or try Safe Launch.",
            exitCode,
            fallbackEv,
            [
                "Inspect the full session log in Control centre → Session log.",
                "Try Safe Launch to test without patches, graphics overrides, or upscaler/FG.",
            ],
            RecommendSafeLaunch: true);
    }

    public static KytyBridge.Command BuildSafeLaunchCommand(Game game)
    {
        // Temporarily override ONLY in memory for this single launch — never overwrites the player's saved profile!
        var cmd = KytyBridge.Build(game.Path, game.TitleId);
        var args = new List<string>(cmd.Arguments);
        // Strip --game-patch <path>
        for (var i = args.Count - 2; i >= 0; i--)
        {
            if (args[i] == "--game-patch")
            {
                args.RemoveRange(i, 2);
                break;
            }
        }
        var env = new Dictionary<string, string?>(cmd.Environment, StringComparer.Ordinal)
        {
            ["KYTY_UPSCALER"] = "game",
            ["KYTY_FRAMEGEN"] = "off",
            ["KYTY_SHARP_FG_MODE"] = "off",
            ["KYTYPS5_SAFE_LAUNCH"] = "1",
        };
        env.Remove("KYTY_NATIVE_UPSCALER_BUILD");
        env.Remove("KYTYPS5_GRAPHICS_SETTINGS");
        env.Remove("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP");
        env.Remove("KYTY_NATIVE_GPU_ATOMIC_ALIGN");
        env.Remove("KYTY_FLIP_RATE");
        return new KytyBridge.Command(cmd.Exe, args, env);
    }

    public static string? SnapshotProfile(string titleId, string ebootPath)
    {
        var prof = KytyBridge.ProfileFile(titleId, ebootPath);
        if (!File.Exists(prof)) return null;
        Directory.CreateDirectory(ProfileBackupDir);
        var stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture);
        var baseName = Path.GetFileName(prof);
        var dest = Path.Combine(ProfileBackupDir, $"{baseName}.{stamp}.bak");
        File.Copy(prof, dest, overwrite: true);
        if (File.Exists(prof + ".graphics.json"))
            File.Copy(prof + ".graphics.json", dest + ".graphics.json", overwrite: true);
        return dest;
    }

    public static (bool Ok, string Message) RollbackLastProfile(string titleId, string ebootPath)
    {
        if (!Directory.Exists(ProfileBackupDir)) return (false, "No profile backups exist yet for this game.");
        var prof = KytyBridge.ProfileFile(titleId, ebootPath);
        var prefix = Path.GetFileName(prof) + ".";
        var latest = Directory.EnumerateFiles(ProfileBackupDir, "*.bak")
            .Where(f => Path.GetFileName(f).StartsWith(prefix, StringComparison.Ordinal))
            .OrderByDescending(f => f, StringComparer.Ordinal)
            .FirstOrDefault();
        if (latest is null) return (false, "No profile backup found for this game.");
        Directory.CreateDirectory(Path.GetDirectoryName(prof)!);
        File.Copy(latest, prof + ".tmp", overwrite: true);
        File.Move(prof + ".tmp", prof, overwrite: true);
        if (File.Exists(latest + ".graphics.json"))
        {
            File.Copy(latest + ".graphics.json", prof + ".graphics.json.tmp", overwrite: true);
            File.Move(prof + ".graphics.json.tmp", prof + ".graphics.json", overwrite: true);
        }
        return (true, $"Restored profile backup {Path.GetFileName(latest)}.");
    }

    public static string RedactText(string raw)
    {
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile, Environment.SpecialFolderOption.DoNotVerify);
        if (string.IsNullOrEmpty(home)) home = Environment.GetEnvironmentVariable("HOME") ?? "";
        var user = Environment.UserName;
        var s = raw;
        if (!string.IsNullOrEmpty(home))
            s = s.Replace(home, "<HOME>", StringComparison.Ordinal);
        if (!string.IsNullOrEmpty(user) && user.Length >= 3)
            s = Regex.Replace(s, @"/home/" + Regex.Escape(user) + @"\b", "<HOME>");
        s = Regex.Replace(s, @"(/[^\s""']+\.(?:zar|lz4))(?:!/[^\s""']*)?", "<GAME-ARCHIVE>", RegexOptions.IgnoreCase);
        s = Regex.Replace(s, @"(/[^\s""']+/eboot\.bin)", "<GAME-EBOOT>", RegexOptions.IgnoreCase);
        return s;
    }

    public static string ExportRedactedReport(Game? game, CrashDiagnosis diagnosis, string? sessionLogPath)
    {
        var reportsDir = Path.Combine(StateRoot, "reports");
        Directory.CreateDirectory(reportsDir);
        var tid = game?.TitleId ?? "session";
        var outPath = Path.Combine(reportsDir, $"crash-report-{tid}-{DateTime.UtcNow:yyyyMMdd-HHmmss}.txt");
        var sb = new StringBuilder();
        sb.AppendLine("KytyPS5 Native BC-250 — Redacted Local Crash Report (Opt-in, Never Auto-Uploaded)");
        sb.AppendLine($"Generated (UTC): {DateTime.UtcNow:yyyy-MM-ddTHH:mm:ssZ}");
        if (game is not null)
            sb.AppendLine($"Title: {game.TitleId}  Version: {game.Version}");
        sb.AppendLine($"Exit Code: {diagnosis.ExitCode}  Category: {diagnosis.Category}");
        sb.AppendLine($"Diagnosis: {diagnosis.Title}");
        sb.AppendLine($"Summary: {diagnosis.Summary}");
        sb.AppendLine();
        sb.AppendLine("--- Evidence ---");
        foreach (var e in diagnosis.EvidenceLines) sb.AppendLine("  " + RedactText(e));
        sb.AppendLine();
        sb.AppendLine("--- Suggestions ---");
        foreach (var sug in diagnosis.Suggestions) sb.AppendLine("  • " + sug);
        sb.AppendLine();
        sb.AppendLine("--- Redacted Session Log Tail (last 120 lines) ---");
        var tail = new List<string>();
        ReadTailLines(sessionLogPath, 120, tail);
        foreach (var l in tail) sb.AppendLine(RedactText(l));
        File.WriteAllText(outPath, sb.ToString(), new UTF8Encoding(false));
        return outPath;
    }

    private static void ReadTailLines(string? path, int maxLines, List<string> dest, string prefix = "")
    {
        if (string.IsNullOrEmpty(path) || !File.Exists(path)) return;
        try
        {
            foreach (var line in File.ReadLines(path).TakeLast(maxLines))
                dest.Add(prefix + line);
        }
        catch { }
    }
}
