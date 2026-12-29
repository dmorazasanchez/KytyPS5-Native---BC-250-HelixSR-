namespace KytyPS5;

internal static class SaveAndProfileVerification
{
    public static void Run(string root, Action<bool, string> check)
    {
        var work = Path.Combine(root, "save-profile-test");
        var gameDir = Path.Combine(work, "DemoGame");
        Directory.CreateDirectory(Path.Combine(gameDir, "sce_sys"));
        var eboot = Path.Combine(gameDir, "eboot.bin");
        File.WriteAllText(eboot, "fixture");
        File.WriteAllText(Path.Combine(gameDir, "sce_sys/param.json"),
            """{"titleId":"PPSA88888","contentVersion":"01.002.000","localizedParameters":{"en-US":{"titleName":"Save & Profile Test"}}}""");
        var game = Game.Read(eboot);

        var prevSave = Environment.GetEnvironmentVariable("KYTYPS5_SAVE_ROOT");
        var prevBak = Environment.GetEnvironmentVariable("KYTYPS5_SAVE_BACKUP_ROOT");
        var saveRoot = Path.Combine(work, "_SaveData");
        var bakRoot = Path.Combine(work, "save-backups");
        Environment.SetEnvironmentVariable("KYTYPS5_SAVE_ROOT", saveRoot);
        Environment.SetEnvironmentVariable("KYTYPS5_SAVE_BACKUP_ROOT", bakRoot);

        try
        {
            // 1. Save backup + SHA-256 verified restore + pre-restore safety backup
            var slotDir = Path.Combine(saveRoot, game.TitleId, "slot0");
            Directory.CreateDirectory(slotDir);
            var saveFile = Path.Combine(slotDir, "save.dat");
            File.WriteAllText(saveFile, "ORIGINAL-SAVE-STATE-V1");

            var (okBak, _, entry) = SaveAndProfileTools.CreateSaveBackup(game, "checkpoint");
            check(okBak && entry is not null && File.Exists(entry.ZipPath) && entry.ZipSha256.Length == 64,
                "Save backup creates SHA-256 verified zip archive in isolated backup folder");

            // Mutate live save, then restore
            File.WriteAllText(saveFile, "CORRUPTED-OR-NEW-SAVE-V2");
            var (okRes, _) = SaveAndProfileTools.RestoreSaveBackup(game, entry!);
            var backupsAfter = SaveAndProfileTools.ListSaveBackups(game.TitleId);
            check(okRes && File.ReadAllText(saveFile) == "ORIGINAL-SAVE-STATE-V1" &&
                  backupsAfter.Any(b => b.ZipPath.Contains("pre-restore", StringComparison.Ordinal)),
                "Save restore verifies SHA-256, creates pre-restore safety backup, and restores exact save bytes");

            // Tampered backup rejected
            var badEntry = entry! with { ZipSha256 = "0000000000000000000000000000000000000000000000000000000000000000" };
            var (okBad, _) = SaveAndProfileTools.RestoreSaveBackup(game, badEntry);
            check(!okBad, "Tampered save backup is rejected on SHA-256 mismatch");

            // 2. Sanitized local profile export / import (strips local paths, validates TitleId + Version)
            var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile, Environment.SpecialFolderOption.DoNotVerify);
            if (string.IsNullOrEmpty(home)) home = Environment.GetEnvironmentVariable("HOME") ?? "/home/testuser";
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string>
            {
                ["upscaler"] = "hlx_fsr4",
                ["upscale_preset"] = "quality",
                ["patch"] = $"{home}/secret-patch.json",
                ["addcont"] = $"{home}/secret-dlc",
            });
            var exportPath = Path.Combine(work, "exported.kyty-profile.json");
            var (okExp, _, _) = SaveAndProfileTools.ExportSanitizedProfile(game, exportPath);
            var exportedText = File.ReadAllText(exportPath);
            check(okExp &&
                  exportedText.Contains("hlx_fsr4", StringComparison.Ordinal) &&
                  !exportedText.Contains(home, StringComparison.Ordinal) &&
                  !exportedText.Contains("secret-patch", StringComparison.Ordinal) &&
                  !exportedText.Contains("secret-dlc", StringComparison.Ordinal),
                "Sanitized profile export strips personal paths while preserving tuning settings");

            // Import into matching title/version succeeds; mismatched version is rejected
            KytyBridge.Save(game.TitleId, eboot, new Dictionary<string, string> { ["upscaler"] = "game" });
            var (okImp, _) = SaveAndProfileTools.ImportSanitizedProfile(game, exportPath);
            check(okImp && KytyBridge.Load(game.TitleId, eboot)["upscaler"] == "hlx_fsr4",
                "Sanitized profile import restores tuning settings cleanly");

            var otherGame = game with { Version = "09.999.000" };
            var (okMismatch, _) = SaveAndProfileTools.ImportSanitizedProfile(otherGame, exportPath);
            check(!okMismatch, "Profile import rejects mismatched game version");
        }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_SAVE_ROOT", prevSave);
            Environment.SetEnvironmentVariable("KYTYPS5_SAVE_BACKUP_ROOT", prevBak);
        }
    }
}
