using System.Globalization;
using System.Net.Http;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using SharpEmu.HLE.FileSystem;

namespace KytyPS5;

internal sealed record TrustedPatchSource(string Id, string Name, string IndexUrl, string BaseFileUrl, string HostAllowlist);

internal sealed record RemotePatchCandidate(
    string SourceId,
    string SourceName,
    string SourceUrl,
    string FileName,
    string TitleId,
    string Version,
    string Process,
    string? GameName,
    string? Credits,
    string? ExpectedExecutableSha256,
    string PatchSha256,
    string RawJson,
    int ModCount,
    List<string> ModNames);

internal sealed record PatchPreview(
    RemotePatchCandidate Candidate,
    string TargetPath,
    bool ExistingPatchPresent,
    string ExecutableSha256Status, // "verified" | "not_declared" | "mismatch" | "unreadable"
    string? ActualExecutableSha256,
    List<string> NewMods,
    List<string> UpdatedMods,
    List<string> PreservedUserMods,
    bool SafeToApply,
    string? BlockReason);

internal sealed record PatchApplyResult(
    bool Ok,
    string Message,
    string TargetPath,
    string? BackupPath,
    int TotalMods,
    int PreservedEnabledCount);

internal static class PatchUpdater
{
    public static readonly TrustedPatchSource[] DefaultSources =
    [
        new("hen-cheats-collection",
            "TeeKay87 HEN-Cheats-Collection (GitHub)",
            "https://raw.githubusercontent.com/TeeKay87/HEN-Cheats-Collection/master/cheats/json.txt",
            "https://raw.githubusercontent.com/TeeKay87/HEN-Cheats-Collection/master/cheats/json/",
            "raw.githubusercontent.com"),
        new("kytyps5-modules",
            "KytyPS5-Modules (Official)",
            "https://kytyps5.github.io/KytyPS5-Modules/patches/index.txt",
            "https://kytyps5.github.io/KytyPS5-Modules/patches/",
            "kytyps5.github.io"),
    ];

    public static string PatchRoot =>
        Environment.GetEnvironmentVariable("KYTYPS5_PATCH_ROOT")
        ?? Path.Combine(
            Environment.GetEnvironmentVariable("KYTYPS5_DATA_ROOT")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share", "KytyPS5-Beta"),
            "runtime", "_Patches");

    public static string BackupDir => Path.Combine(PatchRoot, ".backup");

    public static IReadOnlyList<TrustedPatchSource> GetActiveSources()
    {
        var overrideEnv = Environment.GetEnvironmentVariable("KYTYPS5_PATCH_SOURCES_OVERRIDE");
        if (!string.IsNullOrWhiteSpace(overrideEnv))
        {
            try
            {
                var custom = JsonSerializer.Deserialize<List<TrustedPatchSource>>(overrideEnv);
                if (custom is { Count: > 0 }) return custom;
            }
            catch { }
        }
        return DefaultSources;
    }

    public static bool IsTrustedUrl(string url, TrustedPatchSource source)
    {
        if (!Uri.TryCreate(url, UriKind.Absolute, out var uri)) return false;
        if (uri.Scheme == "https")
            return string.Equals(uri.Host, source.HostAllowlist, StringComparison.OrdinalIgnoreCase);
        // Allow http://127.0.0.1 only when explicitly overridden for isolated offline tests
        if (uri.Scheme == "http" && (uri.Host == "127.0.0.1" || uri.Host == "localhost") &&
            !string.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable("KYTYPS5_PATCH_SOURCES_OVERRIDE")))
            return string.Equals(uri.Host, source.HostAllowlist, StringComparison.OrdinalIgnoreCase);
        return false;
    }

    public static async Task<(List<RemotePatchCandidate> Candidates, List<string> Errors)> CheckForGameAsync(
        Game game,
        HttpClient? httpClient = null,
        CancellationToken ct = default)
    {
        var found = new List<RemotePatchCandidate>();
        var errors = new List<string>();
        using var ownedClient = httpClient is null ? CreateHttpClient() : null;
        var client = httpClient ?? ownedClient!;

        foreach (var source in GetActiveSources())
        {
            if (!IsTrustedUrl(source.IndexUrl, source))
            {
                errors.Add($"{source.Name}: rejected untrusted URL {source.IndexUrl}");
                continue;
            }
            string indexBody;
            try
            {
                indexBody = await client.GetStringAsync(source.IndexUrl, ct);
            }
            catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException)
            {
                errors.Add($"{source.Name}: {ex.Message}");
                continue;
            }

            var matchingFiles = indexBody
                .Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
                .Where(line => line.EndsWith(".json", StringComparison.OrdinalIgnoreCase) &&
                               line.Contains(game.TitleId, StringComparison.OrdinalIgnoreCase) &&
                               !line.Contains("..", StringComparison.Ordinal))
                .Distinct(StringComparer.OrdinalIgnoreCase)
                .Take(8)
                .ToList();

            foreach (var file in matchingFiles)
            {
                var fileUrl = source.BaseFileUrl.TrimEnd('/') + "/" + Uri.EscapeDataString(file);
                if (!IsTrustedUrl(fileUrl, source)) continue;
                try
                {
                    var raw = await client.GetStringAsync(fileUrl, ct);
                    if (raw.Length > 4 * 1024 * 1024) continue; // refuse oversized payloads
                    var parsed = ParseAndValidateCandidate(source, fileUrl, file, raw, game.TitleId, game.Version);
                    if (parsed is not null) found.Add(parsed);
                }
                catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException or JsonException)
                {
                    errors.Add($"{source.Name} ({file}): {ex.Message}");
                }
            }
        }
        return (found, errors);
    }

    public static RemotePatchCandidate? ParseAndValidateCandidate(
        TrustedPatchSource source,
        string sourceUrl,
        string fileName,
        string rawJson,
        string expectedTitleId,
        string expectedVersion)
    {
        var clean = rawJson.TrimStart('\uFEFF');
        using var doc = JsonDocument.Parse(clean);
        var root = doc.RootElement;
        if (root.ValueKind != JsonValueKind.Object) return null;

        var id = root.TryGetProperty("id", out var idEl) && idEl.ValueKind == JsonValueKind.String ? idEl.GetString() : null;
        var ver = root.TryGetProperty("version", out var vEl) && vEl.ValueKind == JsonValueKind.String ? vEl.GetString() : null;
        var proc = root.TryGetProperty("process", out var pEl) && pEl.ValueKind == JsonValueKind.String ? pEl.GetString() ?? "eboot.bin" : "eboot.bin";

        if (!string.Equals(id, expectedTitleId, StringComparison.OrdinalIgnoreCase)) return null;
        if (!string.Equals(ver, expectedVersion, StringComparison.OrdinalIgnoreCase)) return null;
        if (!string.Equals(proc, "eboot.bin", StringComparison.OrdinalIgnoreCase)) return null;
        if (!root.TryGetProperty("mods", out var modsEl) || modsEl.ValueKind != JsonValueKind.Array || modsEl.GetArrayLength() == 0)
            return null;

        var modNames = new List<string>();
        foreach (var mod in modsEl.EnumerateArray())
        {
            if (mod.ValueKind != JsonValueKind.Object) return null;
            if (!mod.TryGetProperty("name", out var nEl) || nEl.ValueKind != JsonValueKind.String) return null;
            if (!mod.TryGetProperty("memory", out var mEl) || mEl.ValueKind != JsonValueKind.Array) return null;
            var name = nEl.GetString() ?? "";
            if (name.Length > 0) modNames.Add(name);
        }

        var gName = root.TryGetProperty("name", out var gn) && gn.ValueKind == JsonValueKind.String ? gn.GetString() : null;
        var credits = root.TryGetProperty("credits", out var cr) ? cr.ToString() : null;
        var exeSha = root.TryGetProperty("verified_executable_sha256", out var sh) && sh.ValueKind == JsonValueKind.String
            ? sh.GetString()?.Trim().ToLowerInvariant()
            : null;
        var patchSha = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(clean))).ToLowerInvariant();

        return new RemotePatchCandidate(
            source.Id, source.Name, sourceUrl, fileName,
            id!, ver!, proc, gName, credits, exeSha, patchSha, clean,
            modNames.Count, modNames);
    }

    public static PatchPreview BuildPreview(Game game, RemotePatchCandidate candidate)
    {
        var targetPath = Path.Combine(PatchRoot, $"{game.TitleId}_{game.Version}.json");
        var existingPresent = File.Exists(targetPath);

        string exeStatus = "not_declared";
        string? actualSha = null;
        string? blockReason = null;
        if (!string.IsNullOrWhiteSpace(candidate.ExpectedExecutableSha256))
        {
            actualSha = ComputeGameExecutableSha256(game.Path);
            if (actualSha is null)
            {
                exeStatus = "unreadable";
                blockReason = "Could not hash game eboot.bin to verify declared executable SHA-256.";
            }
            else if (string.Equals(actualSha, candidate.ExpectedExecutableSha256, StringComparison.OrdinalIgnoreCase))
            {
                exeStatus = "verified";
            }
            else
            {
                exeStatus = "mismatch";
                blockReason = $"Executable SHA-256 mismatch! Patch targets {candidate.ExpectedExecutableSha256[..12]}… but your eboot.bin is {actualSha[..12]}….";
            }
        }

        var existingNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        if (existingPresent)
        {
            try
            {
                using var doc = JsonDocument.Parse(File.ReadAllText(targetPath).TrimStart('\uFEFF'));
                if (doc.RootElement.TryGetProperty("mods", out var mods) && mods.ValueKind == JsonValueKind.Array)
                    foreach (var m in mods.EnumerateArray())
                        if (m.TryGetProperty("name", out var n) && n.ValueKind == JsonValueKind.String && n.GetString() is { Length: > 0 } s)
                            existingNames.Add(s);
            }
            catch { }
        }

        var newMods = candidate.ModNames.Where(n => !existingNames.Contains(n)).ToList();
        var updatedMods = candidate.ModNames.Where(n => existingNames.Contains(n)).ToList();
        var candidateSet = new HashSet<string>(candidate.ModNames, StringComparer.OrdinalIgnoreCase);
        var preservedUserMods = existingNames.Where(n => !candidateSet.Contains(n)).ToList();

        return new PatchPreview(
            candidate, targetPath, existingPresent, exeStatus, actualSha,
            newMods, updatedMods, preservedUserMods,
            SafeToApply: blockReason is null,
            BlockReason: blockReason);
    }

    public static PatchApplyResult ApplyUpdate(Game game, RemotePatchCandidate candidate, bool enableNewMods = false)
    {
        var preview = BuildPreview(game, candidate);
        if (!preview.SafeToApply)
            return new(false, preview.BlockReason ?? "Patch failed safety validation.", preview.TargetPath, null, 0, 0);

        Directory.CreateDirectory(PatchRoot);
        var target = preview.TargetPath;
        string? backupPath = null;

        // Read existing user toggles & user-added mods
        var existingEnabled = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);
        var userCustomMods = new List<JsonObject>();
        if (File.Exists(target))
        {
            Directory.CreateDirectory(BackupDir);
            backupPath = Path.Combine(BackupDir, $"{game.TitleId}_{game.Version}.{DateTime.UtcNow:yyyyMMdd-HHmmss}.json");
            File.Copy(target, backupPath, overwrite: true);

            try
            {
                var oldRoot = JsonNode.Parse(File.ReadAllText(target).TrimStart('\uFEFF'))?.AsObject();
                if (oldRoot?["mods"] is JsonArray oldMods)
                {
                    var incomingNames = new HashSet<string>(candidate.ModNames, StringComparer.OrdinalIgnoreCase);
                    foreach (var item in oldMods)
                    {
                        if (item is not JsonObject mo) continue;
                        var mName = mo["name"]?.GetValue<string>() ?? "";
                        if (mName.Length == 0) continue;
                        var en = mo["enabled"]?.GetValue<bool>() ?? false;
                        existingEnabled[mName] = en;
                        if (!incomingNames.Contains(mName))
                            userCustomMods.Add((JsonObject)mo.DeepClone());
                    }
                }
            }
            catch { }
        }

        // Merge incoming patch, preserving existing toggles and keeping new mods disabled by default
        var newRoot = JsonNode.Parse(candidate.RawJson)?.AsObject()
            ?? throw new InvalidDataException("Invalid JSON patch root.");
        var mergedMods = new JsonArray();
        var preservedEnabledCount = 0;

        if (newRoot["mods"] is JsonArray incomingMods)
        {
            foreach (var item in incomingMods)
            {
                if (item is not JsonObject mo) continue;
                var clone = (JsonObject)mo.DeepClone();
                var mName = clone["name"]?.GetValue<string>() ?? "";
                if (existingEnabled.TryGetValue(mName, out var wasEnabled))
                {
                    clone["enabled"] = wasEnabled;
                    if (wasEnabled) preservedEnabledCount++;
                }
                else
                {
                    clone["enabled"] = enableNewMods;
                }
                mergedMods.Add(clone);
            }
        }
        foreach (var custom in userCustomMods)
        {
            if (custom["enabled"]?.GetValue<bool>() == true) preservedEnabledCount++;
            mergedMods.Add(custom);
        }
        newRoot["mods"] = mergedMods;
        newRoot["_provenance"] = new JsonObject
        {
            ["source_id"] = candidate.SourceId,
            ["source_name"] = candidate.SourceName,
            ["source_url"] = candidate.SourceUrl,
            ["patch_sha256"] = candidate.PatchSha256,
            ["installed_at"] = DateTime.UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ", CultureInfo.InvariantCulture),
        };

        var jsonOut = newRoot.ToJsonString(new JsonSerializerOptions { WriteIndented = true });
        File.WriteAllText(target + ".tmp", jsonOut, new UTF8Encoding(encoderShouldEmitUTF8Identifier: false));
        File.Move(target + ".tmp", target, overwrite: true);

        return new PatchApplyResult(
            true,
            $"Installed {mergedMods.Count} patch mod(s) from {candidate.SourceName} ({preservedEnabledCount} existing enabled toggle(s) preserved; new mods {(enableNewMods ? "enabled" : "disabled until you enable them")}).",
            target, backupPath, mergedMods.Count, preservedEnabledCount);
    }

    public static List<string> ListBackups(string titleId, string version)
    {
        if (!Directory.Exists(BackupDir)) return [];
        var prefix = $"{titleId}_{version}.";
        return Directory.EnumerateFiles(BackupDir, "*.json")
            .Where(f => Path.GetFileName(f).StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
            .OrderByDescending(f => f, StringComparer.Ordinal)
            .ToList();
    }

    public static (bool Ok, string Message) RollbackPatch(string backupPath, string titleId, string version)
    {
        if (!File.Exists(backupPath)) return (false, "Backup file not found.");
        Directory.CreateDirectory(PatchRoot);
        var target = Path.Combine(PatchRoot, $"{titleId}_{version}.json");
        var bytes = File.ReadAllBytes(backupPath);
        File.WriteAllBytes(target + ".tmp", bytes);
        File.Move(target + ".tmp", target, overwrite: true);
        return (true, $"Rolled back {titleId} {version} patch from {Path.GetFileName(backupPath)}.");
    }

    public static string? ComputeGameExecutableSha256(string gamePath)
    {
        try
        {
            if (GameArchive.IsArchive(gamePath))
            {
                using var ar = ZArchive.Open(gamePath);
                if (ar is null) return null;
                var meta = GameArchive.MetadataFolder(gamePath);
                var rootRel = File.Exists(Path.Combine(meta, ".game-root"))
                    ? File.ReadAllText(Path.Combine(meta, ".game-root")).Trim()
                    : "";
                var ebootRel = rootRel.Length == 0 ? "eboot.bin" : rootRel + "/eboot.bin";
                var node = ar.LookUp(ebootRel);
                if (!ar.IsFile(node)) return null;
                using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                var buf = new byte[256 * 1024];
                ulong pos = 0;
                var sz = ar.GetFileSize(node);
                while (pos < sz)
                {
                    var n = ar.Read(node, pos, buf);
                    if (n <= 0) return null;
                    sha.AppendData(buf, 0, n);
                    pos += (ulong)n;
                }
                return Convert.ToHexString(sha.GetHashAndReset()).ToLowerInvariant();
            }
            var eboot = Directory.Exists(gamePath) ? Path.Combine(gamePath, "eboot.bin") : gamePath;
            if (!File.Exists(eboot)) return null;
            using var fs = File.OpenRead(eboot);
            return Convert.ToHexString(SHA256.HashData(fs)).ToLowerInvariant();
        }
        catch { return null; }
    }

    private static HttpClient CreateHttpClient()
    {
        var c = new HttpClient { Timeout = TimeSpan.FromSeconds(15) };
        c.DefaultRequestHeaders.UserAgent.ParseAdd("KytyPS5-Native-BC250/0.1.2");
        return c;
    }
}
