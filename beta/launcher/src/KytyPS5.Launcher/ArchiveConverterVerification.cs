using System.Security.Cryptography;
using System.Text;

namespace KytyPS5;

internal static class ArchiveConverterVerification
{
    public static void Run(string root, Action<bool, string> check)
    {
        var work = Path.Combine(root, "conv-test");
        var srcFolder = Path.Combine(work, "TestGame");
        Directory.CreateDirectory(Path.Combine(srcFolder, "sce_sys"));
        Directory.CreateDirectory(Path.Combine(srcFolder, "data/sub"));

        // Create deterministic multi-block test payload (>150 KiB across 3+ 64 KiB blocks)
        var ebootBytes = new byte[150_000];
        for (var i = 0; i < ebootBytes.Length; i++) ebootBytes[i] = (byte)((i * 31 + (i >> 8)) & 0xFF);
        var ebootPath = Path.Combine(srcFolder, "eboot.bin");
        File.WriteAllBytes(ebootPath, ebootBytes);
        var paramJson = """{"titleId":"PPSA55555","contentVersion":"01.003.000","localizedParameters":{"en-US":{"titleName":"Converter Test"}}}""";
        File.WriteAllText(Path.Combine(srcFolder, "sce_sys/param.json"), paramJson);
        var assetBytes = Encoding.UTF8.GetBytes(new string('A', 70_000) + "TAIL-MARKER-XYZ");
        File.WriteAllBytes(Path.Combine(srcFolder, "data/sub/blob.bin"), assetBytes);

        // Seed per-game profile + graphics + Decky + mock Steam shortcuts.vdf
        KytyBridge.Save("PPSA55555", ebootPath, new Dictionary<string, string> { ["upscaler"] = "hlx_fsr4" });
        File.WriteAllText(KytyBridge.ProfileFile("PPSA55555", ebootPath) + ".graphics.json", """{"overrides":{"lod":1}}""");

        var deckySettings = Path.Combine(work, "decky-settings.json");
        File.WriteAllText(deckySettings, "{\"games\":{\"PPSA55555\":{\"appid\":987654321,\"path\":" + System.Text.Json.JsonSerializer.Serialize(ebootPath) + "}}}");
        var steamDir = Path.Combine(work, "steam-userdata/12345/config");
        Directory.CreateDirectory(steamDir);
        var vdfPath = Path.Combine(steamDir, "shortcuts.vdf");
        // Synthetic binary VDF fragment containing binary appid (0x12345678) + LaunchOptions string containing ebootPath
        using (var ms = new MemoryStream())
        {
            ms.WriteByte(0x00); ms.Write(Encoding.UTF8.GetBytes("shortcuts\0"));
            ms.WriteByte(0x00); ms.Write(Encoding.UTF8.GetBytes("0\0"));
            ms.WriteByte(0x02); ms.Write(Encoding.UTF8.GetBytes("appid\0"));
            ms.Write([0x78, 0x56, 0x34, 0x12]);
            ms.WriteByte(0x01); ms.Write(Encoding.UTF8.GetBytes("LaunchOptions\0"));
            ms.Write(Encoding.UTF8.GetBytes($"\"{ebootPath}\"\0"));
            ms.Write([0x08, 0x08]);
            File.WriteAllBytes(vdfPath, ms.ToArray());
        }

        var prevDecky = Environment.GetEnvironmentVariable("KYTYPS5_DECKY_SETTINGS");
        var prevSteam = Environment.GetEnvironmentVariable("KYTYPS5_STEAM_USERDATA");
        Environment.SetEnvironmentVariable("KYTYPS5_DECKY_SETTINGS", deckySettings);
        Environment.SetEnvironmentVariable("KYTYPS5_STEAM_USERDATA", Path.Combine(work, "steam-userdata"));

        try
        {
            // 1. Folder -> ZAR (Zstd) + verification + identity & Steam shortcut migration
            var zarPath = Path.Combine(work, "TestGame.zar");
            var rZar = ArchiveConverter.ConvertAsync(new ArchiveConvertOptions(
                srcFolder, zarPath, ArchiveTargetFormat.ZarZstd, 6, 2,
                VerifyAfterWrite: true, MigrateIdentity: true, UpdateSteamShortcuts: true, DeleteSourceAfterVerify: false))
                .GetAwaiter().GetResult();
            check(rZar.Ok && rZar.Verified && File.Exists(zarPath) && File.Exists(ebootPath) &&
                  rZar.IntegritySha256 is { Length: 64 },
                "Folder -> ZAR conversion verifies SHA-256 & blocks while preserving original folder");

            // Check profile, graphics, Decky, and Steam VDF migration + preserved appid
            check(KytyBridge.Load("PPSA55555", zarPath)["upscaler"] == "hlx_fsr4" &&
                  File.Exists(KytyBridge.ProfileFile("PPSA55555", zarPath) + ".graphics.json"),
                "Archive conversion migrates per-game profile and graphics settings to the new archive hash");
            var deckyUpdated = File.ReadAllText(deckySettings);
            var vdfBytes = File.ReadAllBytes(vdfPath);
            check(deckyUpdated.Contains("987654321", StringComparison.Ordinal) &&
                  deckyUpdated.Contains("TestGame.zar", StringComparison.Ordinal) &&
                  Encoding.UTF8.GetString(vdfBytes).Contains(zarPath, StringComparison.Ordinal) &&
                  vdfBytes.AsSpan().IndexOf(new byte[] { 0x78, 0x56, 0x34, 0x12 }) >= 0,
                "Archive conversion updates Decky & Steam shortcut paths while preserving binary Steam appid");

            // 2. Direct ZAR -> KYL4 transcode (zero disk extraction)
            var kyl4Path = Path.Combine(work, "TestGame.lz4");
            var rKyl4 = ArchiveConverter.ConvertAsync(new ArchiveConvertOptions(
                zarPath, kyl4Path, ArchiveTargetFormat.Kyl4Lz4, 4, 2,
                VerifyAfterWrite: true, MigrateIdentity: true, UpdateSteamShortcuts: false, DeleteSourceAfterVerify: false))
                .GetAwaiter().GetResult();
            check(rKyl4.Ok && rKyl4.Verified && File.Exists(kyl4Path),
                "Direct ZAR -> KYL4 transcode produces verified KYL4 archive");

            // 3. Reverse KYL4 -> ZAR transcode
            var zar2Path = Path.Combine(work, "TestGame-roundtrip.zar");
            var rZar2 = ArchiveConverter.ConvertAsync(new ArchiveConvertOptions(
                kyl4Path, zar2Path, ArchiveTargetFormat.ZarZstd, 3, 2,
                VerifyAfterWrite: true, MigrateIdentity: false, UpdateSteamShortcuts: false, DeleteSourceAfterVerify: false))
                .GetAwaiter().GetResult();
            check(rZar2.Ok && rZar2.Verified && File.Exists(zar2Path),
                "Reverse KYL4 -> ZAR transcode succeeds and passes SHA-256 integrity verification");

            // 4. Extract KYL4 -> Folder & verify byte-for-byte SHA-256 identity against original files
            var extractedDir = Path.Combine(work, "TestGame-extracted");
            var rExt = ArchiveConverter.ConvertAsync(new ArchiveConvertOptions(
                kyl4Path, extractedDir, ArchiveTargetFormat.Folder, 0, 2,
                VerifyAfterWrite: true, MigrateIdentity: false, UpdateSteamShortcuts: false, DeleteSourceAfterVerify: false))
                .GetAwaiter().GetResult();
            check(rExt.Ok && rExt.Verified &&
                  SHA256.HashData(File.ReadAllBytes(Path.Combine(extractedDir, "eboot.bin"))).SequenceEqual(SHA256.HashData(ebootBytes)) &&
                  SHA256.HashData(File.ReadAllBytes(Path.Combine(extractedDir, "data/sub/blob.bin"))).SequenceEqual(SHA256.HashData(assetBytes)),
                "KYL4 -> Folder extraction matches original files byte-for-byte");

            // 5. Corrupt archive rejected by verifier
            var corrupted = Path.Combine(work, "Corrupt.lz4");
            File.Copy(kyl4Path, corrupted);
            using (var fs = File.Open(corrupted, FileMode.Open, FileAccess.ReadWrite))
            {
                fs.Position = 12;
                fs.WriteByte((byte)(fs.ReadByte() ^ 0xFF));
            }
            check(!ArchiveConverter.VerifyArchiveIntegrity(corrupted, expectKyl4: true, expectEboot: true),
                "Archive verifier detects single-bit corruption via SHA-256 integrity hash");

            // 6. Cancellation cleans up temporary file and preserves original
            using var cts = new CancellationTokenSource();
            cts.Cancel();
            var cancelledOut = Path.Combine(work, "Cancelled.lz4");
            var rCancel = ArchiveConverter.ConvertAsync(new ArchiveConvertOptions(
                srcFolder, cancelledOut, ArchiveTargetFormat.Kyl4Lz4, 0, 1, true, false, false, false), null, cts.Token)
                .GetAwaiter().GetResult();
            check(!rCancel.Ok && !File.Exists(cancelledOut) &&
                  !Directory.EnumerateFiles(work, "*.kyty-converting-*").Any(),
                "Cancelled conversion removes temporary files and preserves original");
        }
        finally
        {
            Environment.SetEnvironmentVariable("KYTYPS5_DECKY_SETTINGS", prevDecky);
            Environment.SetEnvironmentVariable("KYTYPS5_STEAM_USERDATA", prevSteam);
        }
    }
}
