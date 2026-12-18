using System.Globalization;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace KytyPS5;

internal sealed record SaveBackupEntry(
    string TitleId,
    string ZipPath,
    string CreatedAt,
    int FileCount,
    long TotalBytes,
    string ZipSha256);

internal sealed record ExportedProfileBundle(
    string Schema,
    string ExportedAt,
    string TitleId,
    string ContentVersion,
    string GameName,
    string HardwareSummary,
    Dictionary<string, string> Settings,
    Dictionary<string, double> GraphicsOverrides);

internal static class SaveAndProfileTools
{
    private static readonly HashSet<string> PathBearingSettingKeys = new(StringComparer.OrdinalIgnoreCase)
    {
        "patch", "addcont", "extraArguments", "keymap",
    };

    public static string SaveDataRoot =>
        Environment.GetEnvironmentVariable("KYTYPS5_SAVE_ROOT")
        ?? Path.Combine(
            Environment.GetEnvironmentVariable("KYTYPS5_DATA_ROOT")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share", "KytyPS5-Beta"),
            "runtime", "_SaveData");

    public static string SaveBackupRoot =>
        Environment.GetEnvironmentVariable("KYTYPS5_SAVE_BACKUP_ROOT")
        ?? Path.Combine(
            Environment.GetEnvironmentVariable("KYTYPS5_DATA_ROOT")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share", "KytyPS5-Beta"),
            "save-backups");

    public static (bool Ok, string Message, SaveBackupEntry? Entry) CreateSaveBackup(Game game, string? label = null)
    {
        var saveDir = Path.Combine(SaveDataRoot, game.TitleId);
        if (!Directory.Exists(saveDir))
            return (false, $"No save folder found at _SaveData/{game.TitleId} yet.", null);

        var files = Directory.EnumerateFiles(saveDir, "*", SearchOption.AllDirectories).ToList();
        if (files.Count == 0)
            return (false, $"Save folder _SaveData/{game.TitleId} is empty.", null);

        var outDir = Path.Combine(SaveBackupRoot, game.TitleId);
        Directory.CreateDirectory(outDir);
        var stamp = DateTime.UtcNow.ToString("yyyyMMdd-HHmmss", CultureInfo.InvariantCulture);
        var tag = string.IsNullOrWhiteSpace(label) ? stamp : $"{stamp}-{SanitizeTag(label)}";
        var zipPath = Path.Combine(outDir, $"{game.TitleId}-{tag}.zip");
        var tmpZip = zipPath + ".tmp";

        long totalBytes = 0;
        try
        {
            using (var archive = ZipFile.Open(tmpZip, ZipArchiveMode.Create))
            {
                foreach (var f in files)
                {
                    var rel = Path.GetRelativePath(saveDir, f).Replace('\\', '/');
                    archive.CreateEntryFromFile(f, rel, CompressionLevel.Optimal);
                    totalBytes += new FileInfo(f).Length;
                }
            }
            File.Move(tmpZip, zipPath, overwrite: true);
            var sha = Sha256File(zipPath);
            var entry = new SaveBackupEntry(
                game.TitleId, zipPath,
                DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
                files.Count, totalBytes, sha);
            File.WriteAllText(zipPath + ".meta.json", JsonSerializer.Serialize(entry, new JsonSerializerOptions { WriteIndented = true }));
            return (true, $"Saved {files.Count} file(s) ({UpdateService.FormatSize(totalBytes)}) to {Path.GetFileName(zipPath)}.", entry);
        }
        catch (Exception ex)
        {
            try { if (File.Exists(tmpZip)) File.Delete(tmpZip); } catch { }
            return (false, "Save backup failed: " + ex.Message, null);
        }
    }

    public static List<SaveBackupEntry> ListSaveBackups(string titleId)
    {
        var dir = Path.Combine(SaveBackupRoot, titleId);
        if (!Directory.Exists(dir)) return [];
        var list = new List<SaveBackupEntry>();
        foreach (var zip in Directory.EnumerateFiles(dir, "*.zip").OrderByDescending(f => f, StringComparer.Ordinal))
        {
            var metaPath = zip + ".meta.json";
            if (File.Exists(metaPath))
            {
                try
                {
                    if (JsonSerializer.Deserialize<SaveBackupEntry>(File.ReadAllText(metaPath)) is { } m)
                    {
                        list.Add(m with { ZipPath = zip });
                        continue;
                    }
                }
                catch { }
            }
            list.Add(new SaveBackupEntry(titleId, zip, File.GetLastWriteTimeUtc(zip).ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
                0, new FileInfo(zip).Length, Sha256File(zip)));
        }
        return list;
    }

    public static (bool Ok, string Message) RestoreSaveBackup(Game game, SaveBackupEntry backup)
    {
        if (!File.Exists(backup.ZipPath))
            return (false, "Backup archive not found: " + backup.ZipPath);

        // Verify SHA-256 before touching live save data
        if (!string.IsNullOrEmpty(backup.ZipSha256))
        {
            var actual = Sha256File(backup.ZipPath);
            if (!string.Equals(actual, backup.ZipSha256, StringComparison.OrdinalIgnoreCase))
                return (false, "Save backup SHA-256 verification failed; refusing restore.");
        }

        var saveDir = Path.Combine(SaveDataRoot, game.TitleId);
        // Take an automatic pre-restore safety snapshot first
        if (Directory.Exists(saveDir) && Directory.EnumerateFiles(saveDir, "*", SearchOption.AllDirectories).Any())
            CreateSaveBackup(game, "pre-restore");

        var staging = saveDir + ".restoring-" + Guid.NewGuid().ToString("N")[..8];
        var stagingFull = Path.GetFullPath(staging) + Path.DirectorySeparatorChar;
        try
        {
            Directory.CreateDirectory(staging);
            using (var archive = ZipFile.OpenRead(backup.ZipPath))
            {
                foreach (var entry in archive.Entries)
                {
                    if (string.IsNullOrEmpty(entry.Name)) continue;
                    var dst = Path.GetFullPath(Path.Combine(staging, entry.FullName));
                    if (!dst.StartsWith(stagingFull, StringComparison.Ordinal))
                        throw new InvalidDataException("Unsafe ZipSlip path in save backup: " + entry.FullName);
                    Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
                    entry.ExtractToFile(dst, overwrite: true);
                }
            }
            Directory.CreateDirectory(SaveDataRoot);
            var oldTemp = saveDir + ".old-" + Guid.NewGuid().ToString("N")[..8];
            if (Directory.Exists(saveDir)) Directory.Move(saveDir, oldTemp);
            Directory.Move(staging, saveDir);
            if (Directory.Exists(oldTemp)) Directory.Delete(oldTemp, recursive: true);
            return (true, $"Restored verified save backup {Path.GetFileName(backup.ZipPath)} (pre-restore safety backup created).");
        }
        catch (Exception ex)
        {
            try { if (Directory.Exists(staging)) Directory.Delete(staging, true); } catch { }
            return (false, "Save restore failed (original save preserved): " + ex.Message);
        }
    }

    // ---- Sanitized Local Profile Export / Import (never auto-uploads) ----

    public static (bool Ok, string Message, string? OutputPath) ExportSanitizedProfile(Game game, string outputPath)
    {
        try
        {
            var raw = KytyBridge.Load(game.TitleId, game.Path);
            var sanitized = new Dictionary<string, string>(StringComparer.Ordinal);
            foreach (var (k, v) in raw)
            {
                if (PathBearingSettingKeys.Contains(k)) continue;
                if (v.Contains("/home/", StringComparison.Ordinal) || v.Contains(".zar", StringComparison.OrdinalIgnoreCase) ||
                    v.Contains(".lz4", StringComparison.OrdinalIgnoreCase))
                    continue;
                sanitized[k] = v;
            }

            var gfxOverrides = new Dictionary<string, double>(StringComparer.Ordinal);
            if (GameGraphicsSettings.FindProfile(game.TitleId, game.Version) is { } gfxProf)
            {
                var cfg = GameGraphicsSettings.ConfigPath(game.TitleId, game.Path);
                gfxOverrides = GameGraphicsSettings.LoadOverrides(gfxProf, cfg);
            }

            // Minimal non-identifying hardware summary
            var hwSummary = $"BC-250 ({Environment.ProcessorCount}T, Linux {Environment.OSVersion.Version.Major}.{Environment.OSVersion.Version.Minor})";
            var bundle = new ExportedProfileBundle(
                "kytyps5-profile-v1",
                DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
                game.TitleId,
                game.Version,
                game.Name,
                hwSummary,
                sanitized,
                gfxOverrides);

            Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(outputPath))!);
            File.WriteAllText(outputPath + ".tmp",
                JsonSerializer.Serialize(bundle, new JsonSerializerOptions { WriteIndented = true }),
                new UTF8Encoding(false));
            File.Move(outputPath + ".tmp", outputPath, overwrite: true);
            return (true, $"Exported sanitized profile ({sanitized.Count} setting(s), {gfxOverrides.Count} graphics override(s)) locally to {outputPath}.", outputPath);
        }
        catch (Exception ex)
        {
            return (false, "Profile export failed: " + ex.Message, null);
        }
    }

    public static (bool Ok, string Message) ImportSanitizedProfile(Game game, string profileFilePath)
    {
        if (!File.Exists(profileFilePath))
            return (false, "Profile file not found: " + profileFilePath);

        ExportedProfileBundle? bundle;
        try { bundle = JsonSerializer.Deserialize<ExportedProfileBundle>(File.ReadAllText(profileFilePath)); }
        catch (Exception ex) { return (false, "Invalid profile JSON: " + ex.Message); }

        if (bundle is null || bundle.Schema != "kytyps5-profile-v1")
            return (false, "Unsupported profile schema (expected kytyps5-profile-v1).");
        if (!string.Equals(bundle.TitleId, game.TitleId, StringComparison.OrdinalIgnoreCase))
            return (false, $"Title ID mismatch: profile is for {bundle.TitleId}, selected game is {game.TitleId}.");
        if (!string.Equals(bundle.ContentVersion, game.Version, StringComparison.OrdinalIgnoreCase))
            return (false, $"Version mismatch: profile is for v{bundle.ContentVersion}, selected game is v{game.Version}.");

        // Snapshot current profile before applying so import is 100% reversible
        CrashDiagnostics.SnapshotProfile(game.TitleId, game.Path);

        var filtered = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (var (k, v) in bundle.Settings)
        {
            if (PathBearingSettingKeys.Contains(k)) continue;
            filtered[k] = v;
        }
        KytyBridge.Save(game.TitleId, game.Path, filtered);

        if (bundle.GraphicsOverrides.Count > 0 && GameGraphicsSettings.FindProfile(game.TitleId, game.Version) is { } gfxProf)
        {
            var cfg = GameGraphicsSettings.ConfigPath(game.TitleId, game.Path);
            GameGraphicsSettings.SaveOverrides(gfxProf, cfg, bundle.GraphicsOverrides, updateLastWorkingIfMissing: false);
        }

        return (true, $"Imported sanitized profile for {game.TitleId} v{game.Version} ({filtered.Count} setting(s), {bundle.GraphicsOverrides.Count} graphics override(s)). Previous profile backed up.");
    }

    private static string Sha256File(string path)
    {
        using var fs = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
    }

    private static string SanitizeTag(string s) =>
        new string(s.Where(c => char.IsLetterOrDigit(c) || c is '-' or '_').Take(24).ToArray());
}
