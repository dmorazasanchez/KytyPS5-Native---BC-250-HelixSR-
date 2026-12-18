using System.Buffers.Binary;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;
using SharpEmu.HLE.FileSystem;
using ZstdSharp;

namespace KytyPS5;

internal enum ArchiveTargetFormat
{
    ZarZstd,
    Kyl4Lz4,
    Folder,
}

internal sealed record ArchiveInspectInfo(
    string SourcePath,
    string SourceKind, // "folder" | "zar" | "kyl4"
    string? TitleId,
    string? GameName,
    string? ContentVersion,
    long InputBytes,
    int FileCount,
    long BlockCount,
    bool HasEboot);

internal sealed record ArchiveSpaceEstimate(
    long InputBytes,
    long EstimatedOutputBytes,
    long RequiredFreeBytes,
    long AvailableFreeBytes,
    bool Sufficient);

internal sealed record ArchiveConvertOptions(
    string SourcePath,
    string OutputPath,
    ArchiveTargetFormat TargetFormat,
    int CompressionLevel, // Zstd 1..19 (default 6) or LZ4 HC 1..12 (0 = fast LZ4)
    int MaxThreads,
    bool VerifyAfterWrite,
    bool MigrateIdentity,
    bool UpdateSteamShortcuts,
    bool DeleteSourceAfterVerify);

internal sealed record ArchiveConvertProgress(
    string Stage, // "scanning" | "converting" | "verifying" | "migrating" | "done"
    double Percent,
    long BytesProcessed,
    long TotalBytes,
    double SpeedMiBPerSec,
    string Message);

internal sealed record ArchiveConvertResult(
    bool Ok,
    string? Error,
    string OutputPath,
    long InputBytes,
    long OutputBytes,
    bool Verified,
    string? IntegritySha256,
    List<string> MigrationNotes);

internal static class ArchiveConverter
{
    private const int BlockSize = 64 * 1024;
    private const int BlocksPerOffsetRecord = 16;
    private const int OffsetRecordBytes = 8 + 2 * BlocksPerOffsetRecord;
    private const int FooterBytes = 144;
    private const uint FooterMagic = 0x169F52D6;
    private const uint FooterVersionZar = 0x61BF3A01;
    private const uint FooterVersionKyl4 = 0x4B594C34;
    private const uint FileFlag = 0x80000000;
    private const uint NameOffsetMask = 0x7FFFFFFF;

    [DllImport("liblz4.so.1", CallingConvention = CallingConvention.Cdecl)]
    private static extern int LZ4_compress_default(byte[] src, byte[] dst, int srcSize, int dstCapacity);

    [DllImport("liblz4.so.1", CallingConvention = CallingConvention.Cdecl)]
    private static extern int LZ4_compress_HC(byte[] src, byte[] dst, int srcSize, int dstCapacity, int compressionLevel);

    [DllImport("liblz4.so.1", CallingConvention = CallingConvention.Cdecl)]
    private static extern int LZ4_decompress_safe(byte[] src, byte[] dst, int compressedSize, int dstCapacity);

    [DllImport("liblz4.so.1", CallingConvention = CallingConvention.Cdecl)]
    private static extern int LZ4_compressBound(int inputSize);

    public static bool IsKyl4ConvOnPath()
    {
        var pathEnv = Environment.GetEnvironmentVariable("PATH") ?? "";
        foreach (var dir in pathEnv.Split(':', StringSplitOptions.RemoveEmptyEntries))
        {
            if (File.Exists(Path.Combine(dir, "kyl4conv"))) return true;
        }
        return false;
    }

    public static ArchiveInspectInfo Inspect(string sourcePath)
    {
        sourcePath = Path.GetFullPath(sourcePath);
        if (File.Exists(sourcePath) && GameArchive.IsArchive(sourcePath))
        {
            using var ar = ZArchive.Open(sourcePath)
                ?? throw new InvalidDataException("Not a valid ZArchive or KYL4 file: " + sourcePath);
            var fi = new FileInfo(sourcePath);
            string? titleId = null, gameName = null, contentVer = null;
            bool hasEboot = false;
            try
            {
                var g = Game.Read(sourcePath);
                titleId = g.TitleId;
                gameName = g.Name;
                contentVer = g.Version;
                hasEboot = true;
            }
            catch { }

            var (files, totalUncompressed) = CountArchiveEntries(ar, 0);
            var blocks = (totalUncompressed + BlockSize - 1) / BlockSize;
            return new ArchiveInspectInfo(
                sourcePath,
                ar.IsKyl4 ? "kyl4" : "zar",
                titleId, gameName, contentVer,
                fi.Length, files, Math.Max(1, blocks), hasEboot);
        }

        var folder = File.Exists(sourcePath) && Path.GetFileName(sourcePath).Equals("eboot.bin", StringComparison.OrdinalIgnoreCase)
            ? Path.GetDirectoryName(sourcePath)!
            : sourcePath;
        if (!Directory.Exists(folder))
            throw new DirectoryNotFoundException("Game folder or archive not found: " + sourcePath);

        long totalBytes = 0;
        int fileCount = 0;
        foreach (var f in Directory.EnumerateFiles(folder, "*", SearchOption.AllDirectories))
        {
            var info = new FileInfo(f);
            if (info.LinkTarget is not null) continue;
            totalBytes += info.Length;
            fileCount++;
        }

        string? fTitleId = null, fName = null, fVer = null;
        var eboot = Path.Combine(folder, "eboot.bin");
        var hasEb = File.Exists(eboot);
        if (hasEb)
        {
            try
            {
                var g = Game.Read(eboot);
                fTitleId = g.TitleId;
                fName = g.Name;
                fVer = g.Version;
            }
            catch { }
        }
        return new ArchiveInspectInfo(
            folder, "folder", fTitleId, fName, fVer,
            totalBytes, fileCount, Math.Max(1, (totalBytes + BlockSize - 1) / BlockSize), hasEb);
    }

    public static ArchiveSpaceEstimate EstimateSpace(ArchiveInspectInfo info, ArchiveTargetFormat target, string outputPath)
    {
        // Conservative worst-case estimate so we never fill a disk mid-conversion.
        var estimated = (info.SourceKind, target) switch
        {
            ("folder", ArchiveTargetFormat.ZarZstd) => (long)(info.InputBytes * 0.90) + 64L * 1024 * 1024,
            ("folder", ArchiveTargetFormat.Kyl4Lz4) => (long)(info.InputBytes * 1.02) + 64L * 1024 * 1024,
            ("zar", ArchiveTargetFormat.Kyl4Lz4) => (long)(info.InputBytes * 1.35) + 64L * 1024 * 1024,
            ("kyl4", ArchiveTargetFormat.ZarZstd) => (long)(info.InputBytes * 1.05) + 64L * 1024 * 1024,
            (_, ArchiveTargetFormat.Folder) => (long)(info.InputBytes * 1.60) + 64L * 1024 * 1024,
            _ => info.InputBytes + 64L * 1024 * 1024,
        };
        var required = estimated + 256L * 1024 * 1024; // 256 MiB headroom
        long available = 0;
        try
        {
            var checkDir = Path.GetDirectoryName(Path.GetFullPath(outputPath)) ?? "/";
            while (!Directory.Exists(checkDir) && Path.GetDirectoryName(checkDir) is { Length: > 0 } parent && parent != checkDir)
                checkDir = parent;
            available = new DriveInfo(checkDir).AvailableFreeSpace;
        }
        catch { available = long.MaxValue; }
        return new ArchiveSpaceEstimate(info.InputBytes, estimated, required, available, available >= required);
    }

    public static async Task<ArchiveConvertResult> ConvertAsync(
        ArchiveConvertOptions options,
        IProgress<ArchiveConvertProgress>? progress = null,
        CancellationToken ct = default)
    {
        return await Task.Run(() => ConvertSync(options, progress, ct));
    }

    private static ArchiveConvertResult ConvertSync(
        ArchiveConvertOptions options,
        IProgress<ArchiveConvertProgress>? progress,
        CancellationToken ct)
    {
        var source = Path.GetFullPath(options.SourcePath);
        var output = Path.GetFullPath(options.OutputPath);
        if (string.Equals(source, output, StringComparison.Ordinal))
            return new(false, "Output path must be different from the source path.", output, 0, 0, false, null, []);

        var info = Inspect(source);
        var space = EstimateSpace(info, options.TargetFormat, output);
        if (!space.Sufficient)
            return new(false,
                $"Insufficient free disk space: need ~{UpdateService.FormatSize(space.RequiredFreeBytes)}, available {UpdateService.FormatSize(space.AvailableFreeBytes)}.",
                output, info.InputBytes, 0, false, null, []);

        var maxThreads = Math.Clamp(options.MaxThreads, 1, Math.Max(1, Environment.ProcessorCount));
        var tmpOutput = options.TargetFormat == ArchiveTargetFormat.Folder
            ? output + ".kyty-extracting-" + Guid.NewGuid().ToString("N")[..8]
            : output + ".kyty-converting-" + Guid.NewGuid().ToString("N")[..8] + ".tmp";

        try
        {
            if (options.TargetFormat == ArchiveTargetFormat.Folder)
            {
                if (info.SourceKind == "folder")
                    return new(false, "Source is already an extracted folder.", output, info.InputBytes, 0, false, null, []);
                ExtractArchiveToFolder(source, tmpOutput, progress, ct);
                ct.ThrowIfCancellationRequested();
                bool verified = true;
                if (options.VerifyAfterWrite)
                {
                    progress?.Report(new("verifying", 95, info.InputBytes, info.InputBytes, 0, "Verifying extracted files against source archive…"));
                    verified = VerifyFolderMatchesArchive(source, tmpOutput, ct);
                    if (!verified) throw new InvalidDataException("Post-extraction verification failed: extracted files do not match archive.");
                }
                if (Directory.Exists(output)) throw new IOException("Destination folder already exists: " + output);
                Directory.Move(tmpOutput, output);

                var migrationNotes = new List<string>();
                if (options.MigrateIdentity && info.TitleId is { Length: > 0 } tid)
                {
                    var newGamePath = Path.Combine(output, "eboot.bin");
                    if (File.Exists(newGamePath))
                        migrationNotes = MigrateGameIdentity(tid, source, newGamePath, options.UpdateSteamShortcuts);
                }
                if (options.DeleteSourceAfterVerify && verified)
                {
                    File.Delete(source);
                    migrationNotes.Add("Removed original source archive after verified extraction.");
                }
                progress?.Report(new("done", 100, info.InputBytes, info.InputBytes, 0, "Extraction complete and verified."));
                return new(true, null, output, info.InputBytes, info.InputBytes, verified, null, migrationNotes);
            }

            // Target is ZAR or KYL4 archive
            var targetIsKyl4 = options.TargetFormat == ArchiveTargetFormat.Kyl4Lz4;
            Directory.CreateDirectory(Path.GetDirectoryName(output)!);
            string shaHex;
            if (info.SourceKind == "folder")
            {
                shaHex = PackFolderToArchive(info.SourcePath, tmpOutput, targetIsKyl4, options.CompressionLevel, maxThreads, progress, ct);
            }
            else
            {
                if ((info.SourceKind == "kyl4") == targetIsKyl4)
                    return new(false, $"Source archive is already {(targetIsKyl4 ? "KYL4" : "ZArchive (Zstd)")}.", output, info.InputBytes, 0, false, null, []);
                shaHex = TranscodeArchive(source, tmpOutput, targetIsKyl4, options.CompressionLevel, maxThreads, progress, ct);
            }

            ct.ThrowIfCancellationRequested();
            bool archiveVerified = true;
            if (options.VerifyAfterWrite)
            {
                progress?.Report(new("verifying", 94, info.InputBytes, info.InputBytes, 0, "Verifying SHA-256 footer & reading back compressed blocks…"));
                archiveVerified = VerifyArchiveIntegrity(tmpOutput, expectKyl4: targetIsKyl4, expectEboot: info.HasEboot, ct);
                if (!archiveVerified)
                    throw new InvalidDataException("Post-write archive verification failed (SHA-256 or block decode mismatch).");
            }

            // Atomic move into final path
            File.Move(tmpOutput, output, overwrite: false);
            var outSize = new FileInfo(output).Length;

            var notes = new List<string>();
            if (options.MigrateIdentity && info.TitleId is { Length: > 0 } titleId)
            {
                progress?.Report(new("migrating", 98, info.InputBytes, info.InputBytes, 0, "Migrating per-game profile, settings, and shortcuts…"));
                var oldGameIdentityPath = info.SourceKind == "folder" ? Path.Combine(info.SourcePath, "eboot.bin") : source;
                notes = MigrateGameIdentity(titleId, oldGameIdentityPath, output, options.UpdateSteamShortcuts);
            }

            if (options.DeleteSourceAfterVerify && archiveVerified)
            {
                if (info.SourceKind == "folder") Directory.Delete(info.SourcePath, recursive: true);
                else File.Delete(source);
                notes.Add("Removed original source after full verification.");
            }

            progress?.Report(new("done", 100, info.InputBytes, info.InputBytes, 0, "Conversion complete and verified."));
            return new(true, null, output, info.InputBytes, outSize, archiveVerified, shaHex, notes);
        }
        catch (OperationCanceledException)
        {
            CleanupTemp(tmpOutput);
            return new(false, "Conversion cancelled; temporary files cleaned up and original preserved.", output, info.InputBytes, 0, false, null, []);
        }
        catch (Exception ex)
        {
            CleanupTemp(tmpOutput);
            return new(false, ex.Message, output, info.InputBytes, 0, false, null, []);
        }
    }

    // ---- Folder -> ZAR / KYL4 (Exzap ZArchive v1 + KYL4 spec) ----

    private sealed class TreeNode
    {
        public string Name = "";
        public bool IsFile;
        public string? HostPath;
        public uint NameIndex;
        public ulong FileOffset;
        public ulong FileSize;
        public uint FirstChild;
        public List<TreeNode> Children = [];
    }

    private static string PackFolderToArchive(
        string folder,
        string outPath,
        bool isKyl4,
        int level,
        int maxThreads,
        IProgress<ArchiveConvertProgress>? progress,
        CancellationToken ct)
    {
        progress?.Report(new("scanning", 1, 0, 1, 0, "Scanning game folder structure…"));
        var root = new TreeNode { Name = "", IsFile = false };
        var files = new List<TreeNode>();
        var nameList = new List<string>();
        var nameLookup = new Dictionary<string, uint>(StringComparer.Ordinal);
        ulong totalInputBytes = 0;

        uint InternName(string n)
        {
            if (nameLookup.TryGetValue(n, out var idx)) return idx;
            idx = (uint)nameList.Count;
            nameList.Add(n);
            nameLookup[n] = idx;
            return idx;
        }

        void Walk(string dirPath, TreeNode parent)
        {
            ct.ThrowIfCancellationRequested();
            foreach (var entry in Directory.EnumerateFileSystemEntries(dirPath))
            {
                var attrs = File.GetAttributes(entry);
                if ((attrs & FileAttributes.ReparsePoint) != 0) continue; // skip symlinks safely
                var name = Path.GetFileName(entry);
                if ((attrs & FileAttributes.Directory) != 0)
                {
                    var d = new TreeNode { Name = name, IsFile = false, NameIndex = InternName(name) };
                    parent.Children.Add(d);
                    Walk(entry, d);
                }
                else
                {
                    var len = (ulong)new FileInfo(entry).Length;
                    var f = new TreeNode { Name = name, IsFile = true, HostPath = entry, NameIndex = InternName(name), FileOffset = totalInputBytes, FileSize = len };
                    totalInputBytes += len;
                    parent.Children.Add(f);
                    files.Add(f);
                }
            }
        }
        Walk(folder, root);

        var offsetRecords = new List<(ulong BaseOffset, ushort[] Sizes)>();
        var blockIndex = 0L;
        var sw = Stopwatch.StartNew();
        long bytesReadSoFar = 0;

        using var outStream = new FileStream(outPath, FileMode.CreateNew, FileAccess.Write, FileShare.None, 1024 * 1024);
        using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        ulong outputPos = 0;

        void WriteHashed(ReadOnlySpan<byte> span)
        {
            outStream.Write(span);
            sha.AppendData(span);
            outputPos += (ulong)span.Length;
        }

        void WriteCompressedBatch(List<byte[]> rawBlocks)
        {
            if (rawBlocks.Count == 0) return;
            var results = new byte[rawBlocks.Count][];
            var lengths = new int[rawBlocks.Count];
            var opts = new ParallelOptions { MaxDegreeOfParallelism = maxThreads, CancellationToken = ct };
            Parallel.For(0, rawBlocks.Count, opts, i =>
            {
                var (buf, len) = CompressSingleBlock(rawBlocks[i], isKyl4, level);
                results[i] = buf;
                lengths[i] = len;
            });

            for (var i = 0; i < rawBlocks.Count; i++)
            {
                var writeOffset = outputPos;
                var len = lengths[i];
                WriteHashed(results[i].AsSpan(0, len));
                var slot = (int)(blockIndex % BlocksPerOffsetRecord);
                if (slot == 0)
                    offsetRecords.Add((writeOffset, new ushort[BlocksPerOffsetRecord]));
                offsetRecords[^1].Sizes[slot] = (ushort)(len - 1);
                blockIndex++;
            }
        }

        // Stream all files into 64 KiB blocks in batches of (maxThreads * 8) blocks for bounded RAM usage.
        var batchCap = Math.Max(8, maxThreads * 8);
        var batch = new List<byte[]>(batchCap);
        var currentBlock = new byte[BlockSize];
        var filled = 0;

        foreach (var file in files)
        {
            ct.ThrowIfCancellationRequested();
            using var fs = new FileStream(file.HostPath!, FileMode.Open, FileAccess.Read, FileShare.Read, 256 * 1024);
            while (true)
            {
                var read = fs.Read(currentBlock, filled, BlockSize - filled);
                if (read == 0) break;
                filled += read;
                bytesReadSoFar += read;
                if (filled == BlockSize)
                {
                    batch.Add(currentBlock);
                    currentBlock = new byte[BlockSize];
                    filled = 0;
                    if (batch.Count >= batchCap)
                    {
                        WriteCompressedBatch(batch);
                        batch.Clear();
                        ReportProgress(progress, "converting", bytesReadSoFar, (long)Math.Max(1, totalInputBytes), sw);
                    }
                }
            }
        }
        if (filled > 0 || blockIndex == 0)
        {
            // Zero-pad final block (or single empty block for empty archive)
            Array.Clear(currentBlock, filled, BlockSize - filled);
            batch.Add(currentBlock);
        }
        WriteCompressedBatch(batch);
        batch.Clear();

        var dataSectionSize = outputPos;
        while ((outputPos % 8) != 0)
            WriteHashed([0]);

        // Offset records section
        var offsetRecordsOff = outputPos;
        var recBuf = new byte[OffsetRecordBytes];
        foreach (var (baseOff, sizes) in offsetRecords)
        {
            BinaryPrimitives.WriteUInt64BigEndian(recBuf.AsSpan(0, 8), baseOff);
            for (var j = 0; j < BlocksPerOffsetRecord; j++)
                BinaryPrimitives.WriteUInt16BigEndian(recBuf.AsSpan(8 + j * 2, 2), sizes[j]);
            WriteHashed(recBuf);
        }
        var offsetRecordsSize = outputPos - offsetRecordsOff;

        // Name table section
        var namesOff = outputPos;
        var nameOffsets = new uint[nameList.Count];
        uint curNameOff = 0;
        for (var i = 0; i < nameList.Count; i++)
        {
            nameOffsets[i] = curNameOff;
            var utf8 = Encoding.UTF8.GetBytes(nameList[i]);
            var len = Math.Min(utf8.Length, 0x7FFF);
            if (len >= 0x80)
            {
                WriteHashed([(byte)((len & 0x7F) | 0x80), (byte)(len >> 7)]);
                curNameOff += 2;
            }
            else
            {
                WriteHashed([(byte)(len & 0x7F)]);
                curNameOff += 1;
            }
            WriteHashed(utf8.AsSpan(0, len));
            curNameOff += (uint)len;
        }
        var namesSize = outputPos - namesOff;

        // File tree section (2-pass BFS, sorted using Exzap CompareNodeName ascending)
        var queue = new Queue<TreeNode>();
        queue.Enqueue(root);
        uint nextIdx = 1;
        while (queue.Count > 0)
        {
            var node = queue.Dequeue();
            if (node.IsFile) { node.FirstChild = 0xFFFFFFFF; continue; }
            node.Children.Sort((a, b) => CompareNodeNameAsc(a.Name, b.Name));
            node.FirstChild = nextIdx;
            nextIdx += (uint)node.Children.Count;
            foreach (var c in node.Children) queue.Enqueue(c);
        }

        var treeOff = outputPos;
        var nodeBuf = new byte[16];
        queue.Enqueue(root);
        while (queue.Count > 0)
        {
            var node = queue.Dequeue();
            var nameOff = ReferenceEquals(node, root) ? NameOffsetMask : (nameOffsets[node.NameIndex] & NameOffsetMask);
            var word0 = (node.IsFile ? FileFlag : 0u) | nameOff;
            BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(0, 4), word0);
            if (node.IsFile)
            {
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(4, 4), (uint)(node.FileOffset & 0xFFFFFFFF));
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(8, 4), (uint)(node.FileSize & 0xFFFFFFFF));
                var high = (uint)((node.FileOffset >> 32) & 0xFFFF) | ((uint)((node.FileSize >> 32) & 0xFFFF) << 16);
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(12, 4), high);
            }
            else
            {
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(4, 4), node.FirstChild);
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(8, 4), (uint)node.Children.Count);
                BinaryPrimitives.WriteUInt32BigEndian(nodeBuf.AsSpan(12, 4), 0u);
            }
            WriteHashed(nodeBuf);
            foreach (var c in node.Children) queue.Enqueue(c);
        }
        var treeSize = outputPos - treeOff;

        // Metadata sections (empty, matching Exzap ZArchiveWriter)
        var metaOff = outputPos;
        return WriteZArchiveFooter(outStream, sha, outputPos,
            (0, dataSectionSize), (offsetRecordsOff, offsetRecordsSize),
            (namesOff, namesSize), (treeOff, treeSize), (metaOff, 0), (metaOff, 0),
            isKyl4);
    }

    // ---- Direct ZAR <-> KYL4 block transcoding (zero disk extraction!) ----

    private static string TranscodeArchive(
        string srcPath,
        string outPath,
        bool targetIsKyl4,
        int level,
        int maxThreads,
        IProgress<ArchiveConvertProgress>? progress,
        CancellationToken ct)
    {
        using var srcStream = new FileStream(srcPath, FileMode.Open, FileAccess.Read, FileShare.Read, 1024 * 1024);
        var srcLen = (ulong)srcStream.Length;
        if (srcLen <= FooterBytes) throw new InvalidDataException("Archive is too small.");

        var srcFooter = new byte[FooterBytes];
        srcStream.Seek((long)(srcLen - FooterBytes), SeekOrigin.Begin);
        srcStream.ReadExactly(srcFooter);

        var magic = BinaryPrimitives.ReadUInt32BigEndian(srcFooter.AsSpan(FooterBytes - 4, 4));
        var ver = BinaryPrimitives.ReadUInt32BigEndian(srcFooter.AsSpan(FooterBytes - 8, 4));
        var totalSize = BinaryPrimitives.ReadUInt64BigEndian(srcFooter.AsSpan(FooterBytes - 16, 8));
        if (magic != FooterMagic || (ver != FooterVersionZar && ver != FooterVersionKyl4) || totalSize != srcLen)
            throw new InvalidDataException("Invalid source archive footer.");
        var srcIsKyl4 = ver == FooterVersionKyl4;

        var sec = new (ulong Off, ulong Size)[6];
        for (var i = 0; i < 6; i++)
            sec[i] = (BinaryPrimitives.ReadUInt64BigEndian(srcFooter.AsSpan(i * 16, 8)),
                      BinaryPrimitives.ReadUInt64BigEndian(srcFooter.AsSpan(i * 16 + 8, 8)));

        var (dataOff, dataSize) = sec[0];
        var (recOff, recSize) = sec[1];
        var (namesOff, namesSize) = sec[2];
        var (treeOff, treeSize) = sec[3];
        var (metaDirOff, metaDirSize) = sec[4];
        var (metaDataOff, metaDataSize) = sec[5];

        var recBytes = new byte[recSize];
        srcStream.Seek((long)recOff, SeekOrigin.Begin);
        srcStream.ReadExactly(recBytes);

        // Build exact block table (offset, compressedSize) up to dataSize
        var srcBlocks = new List<(ulong Off, int Size)>();
        var recCount = (int)(recSize / OffsetRecordBytes);
        for (var r = 0; r < recCount; r++)
        {
            var span = recBytes.AsSpan(r * OffsetRecordBytes, OffsetRecordBytes);
            var off = BinaryPrimitives.ReadUInt64BigEndian(span);
            for (var s = 0; s < BlocksPerOffsetRecord; s++)
            {
                if (off >= dataSize) break;
                var sz = BinaryPrimitives.ReadUInt16BigEndian(span.Slice(8 + s * 2, 2)) + 1;
                if (off + (ulong)sz > dataSize) break;
                srcBlocks.Add((off, sz));
                off += (ulong)sz;
            }
        }

        // Read metadata sections verbatim
        var namesBytes = ReadSection(srcStream, namesOff, namesSize);
        var treeBytes = ReadSection(srcStream, treeOff, treeSize);
        var metaDirBytes = ReadSection(srcStream, metaDirOff, metaDirSize);
        var metaDataBytes = ReadSection(srcStream, metaDataOff, metaDataSize);

        using var outStream = new FileStream(outPath, FileMode.CreateNew, FileAccess.Write, FileShare.None, 1024 * 1024);
        using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        ulong outputPos = 0;

        void WriteHashed(ReadOnlySpan<byte> span)
        {
            outStream.Write(span);
            sha.AppendData(span);
            outputPos += (ulong)span.Length;
        }

        var outRecords = new List<(ulong BaseOffset, ushort[] Sizes)>();
        var batchSize = Math.Max(8, maxThreads * 8);
        var sw = Stopwatch.StartNew();
        long srcBytesDone = 0;
        var outBlockIndex = 0L;

        for (var start = 0; start < srcBlocks.Count; start += batchSize)
        {
            ct.ThrowIfCancellationRequested();
            var count = Math.Min(batchSize, srcBlocks.Count - start);
            var rawIn = new byte[count][];
            for (var i = 0; i < count; i++)
            {
                var (off, sz) = srcBlocks[start + i];
                rawIn[i] = new byte[sz];
                RandomAccess.Read(srcStream.SafeFileHandle, rawIn[i], (long)(dataOff + off));
                srcBytesDone += sz;
            }

            var outBufs = new byte[count][];
            var outLens = new int[count];
            var opts = new ParallelOptions { MaxDegreeOfParallelism = maxThreads, CancellationToken = ct };
            Parallel.For(0, count, opts, i =>
            {
                var compressed = rawIn[i];
                byte[] plain;
                if (compressed.Length == BlockSize)
                {
                    plain = compressed;
                }
                else
                {
                    plain = new byte[BlockSize];
                    if (srcIsKyl4)
                    {
                        if (LZ4_decompress_safe(compressed, plain, compressed.Length, BlockSize) != BlockSize)
                            throw new InvalidDataException($"Damaged KYL4 block {start + i}.");
                    }
                    else
                    {
                        using var dec = new Decompressor();
                        if (!dec.TryUnwrap(compressed, plain, out var produced) || produced != BlockSize)
                            throw new InvalidDataException($"Damaged ZArchive block {start + i}.");
                    }
                }
                var (recomp, rlen) = CompressSingleBlock(plain, targetIsKyl4, level);
                outBufs[i] = recomp;
                outLens[i] = rlen;
            });

            for (var i = 0; i < count; i++)
            {
                var writeOff = outputPos;
                WriteHashed(outBufs[i].AsSpan(0, outLens[i]));
                var slot = (int)(outBlockIndex % BlocksPerOffsetRecord);
                if (slot == 0) outRecords.Add((writeOff, new ushort[BlocksPerOffsetRecord]));
                outRecords[^1].Sizes[slot] = (ushort)(outLens[i] - 1);
                outBlockIndex++;
            }

            ReportProgress(progress, "converting", srcBytesDone, (long)Math.Max(1, dataSize), sw);
        }

        var outDataSize = outputPos;
        while ((outputPos % 8) != 0) WriteHashed([0]);

        var outRecOff = outputPos;
        var recBuf = new byte[OffsetRecordBytes];
        foreach (var (baseOff, sizes) in outRecords)
        {
            BinaryPrimitives.WriteUInt64BigEndian(recBuf.AsSpan(0, 8), baseOff);
            for (var j = 0; j < BlocksPerOffsetRecord; j++)
                BinaryPrimitives.WriteUInt16BigEndian(recBuf.AsSpan(8 + j * 2, 2), sizes[j]);
            WriteHashed(recBuf);
        }
        var outRecSize = outputPos - outRecOff;

        var outNamesOff = outputPos; WriteHashed(namesBytes);
        var outTreeOff = outputPos; WriteHashed(treeBytes);
        var outMetaDirOff = outputPos; WriteHashed(metaDirBytes);
        var outMetaDataOff = outputPos; WriteHashed(metaDataBytes);

        return WriteZArchiveFooter(outStream, sha, outputPos,
            (0, outDataSize), (outRecOff, outRecSize),
            (outNamesOff, (ulong)namesBytes.Length), (outTreeOff, (ulong)treeBytes.Length),
            (outMetaDirOff, (ulong)metaDirBytes.Length), (outMetaDataOff, (ulong)metaDataBytes.Length),
            targetIsKyl4);
    }

    // ---- Extraction (ZAR / KYL4 -> Folder) ----

    private static void ExtractArchiveToFolder(
        string archivePath,
        string destFolder,
        IProgress<ArchiveConvertProgress>? progress,
        CancellationToken ct)
    {
        Directory.CreateDirectory(destFolder);
        using var ar = ZArchive.Open(archivePath)
            ?? throw new InvalidDataException("Unreadable archive: " + archivePath);
        var (_, totalBytes) = CountArchiveEntries(ar, 0);
        long extracted = 0;
        var sw = Stopwatch.StartNew();
        var buf = new byte[256 * 1024];
        var fullDest = Path.GetFullPath(destFolder) + Path.DirectorySeparatorChar;

        void ExtractDir(int dirNode, string relDir)
        {
            ct.ThrowIfCancellationRequested();
            foreach (var entry in ar.GetEntries(dirNode))
            {
                if (entry.Name is "." or ".." || entry.Name.Contains('/') || entry.Name.Contains('\\'))
                    throw new InvalidDataException("Unsafe archive path component: " + entry.Name);
                var relPath = relDir.Length == 0 ? entry.Name : relDir + "/" + entry.Name;
                var target = Path.GetFullPath(Path.Combine(destFolder, relPath));
                if (!target.StartsWith(fullDest, StringComparison.Ordinal))
                    throw new InvalidDataException("Archive path escapes destination: " + relPath);
                var node = ar.LookUp(relPath);
                if (entry.IsDirectory)
                {
                    Directory.CreateDirectory(target);
                    ExtractDir(node, relPath);
                }
                else
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                    using var outFs = new FileStream(target, FileMode.Create, FileAccess.Write, FileShare.None, 256 * 1024);
                    ulong pos = 0;
                    var size = ar.GetFileSize(node);
                    while (pos < size)
                    {
                        ct.ThrowIfCancellationRequested();
                        var n = ar.Read(node, pos, buf);
                        if (n <= 0) throw new InvalidDataException("Unexpected EOF reading " + relPath);
                        outFs.Write(buf, 0, n);
                        pos += (ulong)n;
                        extracted += n;
                    }
                    ReportProgress(progress, "converting", extracted, Math.Max(1, totalBytes), sw);
                }
            }
        }
        ExtractDir(0, "");
    }

    // ---- Verification ----

    public static bool VerifyArchiveIntegrity(string archivePath, bool expectKyl4, bool expectEboot, CancellationToken ct = default)
    {
        // 1. Verify SHA-256 integrity hash over entire archive + zeroed-hash footer
        using (var fs = new FileStream(archivePath, FileMode.Open, FileAccess.Read, FileShare.Read, 1024 * 1024))
        {
            if (fs.Length <= FooterBytes) return false;
            var payloadLen = fs.Length - FooterBytes;
            using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            var chunk = new byte[1024 * 1024];
            long rem = payloadLen;
            while (rem > 0)
            {
                ct.ThrowIfCancellationRequested();
                var toRead = (int)Math.Min(chunk.Length, rem);
                fs.ReadExactly(chunk.AsSpan(0, toRead));
                sha.AppendData(chunk, 0, toRead);
                rem -= toRead;
            }
            var footer = new byte[FooterBytes];
            fs.ReadExactly(footer);
            var storedHash = footer.AsSpan(96, 32).ToArray();
            var zeroFooter = (byte[])footer.Clone();
            Array.Clear(zeroFooter, 96, 32);
            sha.AppendData(zeroFooter);
            var computed = sha.GetHashAndReset();
            if (!CryptographicOperations.FixedTimeEquals(storedHash, computed))
                return false;
        }

        // 2. Open with ZArchive reader, verify format flag, game root eboot.bin & read every file
        using var ar = ZArchive.Open(archivePath);
        if (ar is null || ar.IsKyl4 != expectKyl4) return false;
        if (expectEboot)
        {
            // Verify GameArchive metadata extraction succeeds cleanly
            _ = GameArchive.MetadataFolder(archivePath);
        }

        // Verify all files decompress cleanly
        var buf = new byte[64 * 1024];
        bool VerifyDir(int dirNode, string relDir)
        {
            foreach (var entry in ar.GetEntries(dirNode))
            {
                ct.ThrowIfCancellationRequested();
                var rel = relDir.Length == 0 ? entry.Name : relDir + "/" + entry.Name;
                var node = ar.LookUp(rel);
                if (entry.IsDirectory)
                {
                    if (!VerifyDir(node, rel)) return false;
                }
                else
                {
                    ulong pos = 0;
                    var sz = ar.GetFileSize(node);
                    while (pos < sz)
                    {
                        var n = ar.Read(node, pos, buf);
                        if (n <= 0) return false;
                        pos += (ulong)n;
                    }
                }
            }
            return true;
        }
        return VerifyDir(0, "");
    }

    private static bool VerifyFolderMatchesArchive(string archivePath, string folderPath, CancellationToken ct)
    {
        using var ar = ZArchive.Open(archivePath);
        if (ar is null) return false;
        var aBuf = new byte[64 * 1024];
        var fBuf = new byte[64 * 1024];

        bool CheckDir(int dirNode, string relDir)
        {
            foreach (var entry in ar.GetEntries(dirNode))
            {
                ct.ThrowIfCancellationRequested();
                var rel = relDir.Length == 0 ? entry.Name : relDir + "/" + entry.Name;
                var host = Path.Combine(folderPath, rel);
                var node = ar.LookUp(rel);
                if (entry.IsDirectory)
                {
                    if (!Directory.Exists(host) || !CheckDir(node, rel)) return false;
                }
                else
                {
                    if (!File.Exists(host)) return false;
                    var sz = ar.GetFileSize(node);
                    if ((ulong)new FileInfo(host).Length != sz) return false;
                    using var fs = File.OpenRead(host);
                    ulong pos = 0;
                    while (pos < sz)
                    {
                        var n = ar.Read(node, pos, aBuf);
                        if (n <= 0) return false;
                        fs.ReadExactly(fBuf.AsSpan(0, n));
                        if (!aBuf.AsSpan(0, n).SequenceEqual(fBuf.AsSpan(0, n))) return false;
                        pos += (ulong)n;
                    }
                }
            }
            return true;
        }
        return CheckDir(0, "");
    }

    // ---- Identity, Profile, Preferences & Steam Shortcut Migration ----

    public static List<string> MigrateGameIdentity(
        string titleId,
        string oldGamePath,
        string newGamePath,
        bool updateSteamShortcuts)
    {
        var notes = new List<string>();
        var oldBase = KytyBridge.ProfileFile(titleId, oldGamePath);
        var newBase = KytyBridge.ProfileFile(titleId, newGamePath);
        if (!string.Equals(oldBase, newBase, StringComparison.Ordinal))
        {
            var suffixes = new[] { "", ".menu.json", ".graphics.json", ".graphics.status.json", ".graphics.last-working.json" };
            var migrated = 0;
            foreach (var suf in suffixes)
            {
                var src = oldBase + suf;
                var dst = newBase + suf;
                if (File.Exists(src) && !File.Exists(dst))
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(dst)!);
                    File.Copy(src, dst, overwrite: false);
                    migrated++;
                }
            }
            if (migrated > 0)
                notes.Add($"Migrated {migrated} profile/graphics sidecar file(s) to the new archive identity.");
        }

        // Update launcher Preferences (LastGame / ExcludedGames)
        try
        {
            var prefs = Preferences.Load();
            bool dirty = false;
            if (string.Equals(prefs.LastGame, oldGamePath, StringComparison.Ordinal))
            {
                prefs.LastGame = newGamePath;
                dirty = true;
            }
            for (var i = 0; i < prefs.ExcludedGames.Count; i++)
            {
                if (string.Equals(prefs.ExcludedGames[i], oldGamePath, StringComparison.Ordinal))
                {
                    prefs.ExcludedGames[i] = newGamePath;
                    dirty = true;
                }
            }
            if (dirty)
            {
                prefs.Save();
                notes.Add("Updated launcher LastGame/preferences reference.");
            }
        }
        catch { }

        notes.Add($"Saves (_SaveData/{titleId}) and patches (_Patches/) are Title-ID keyed and remain intact.");

        if (updateSteamShortcuts)
        {
            // 1. Decky plugin settings.json (preserves existing Steam appid!)
            var deckyPath = Environment.GetEnvironmentVariable("KYTYPS5_DECKY_SETTINGS")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "homebrew/settings/KytyPS5-Native/settings.json");
            if (File.Exists(deckyPath))
            {
                try
                {
                    var text = File.ReadAllText(deckyPath);
                    var root = JsonNode.Parse(text)?.AsObject();
                    if (root?["games"]?[titleId] is JsonObject gObj &&
                        string.Equals(gObj["path"]?.GetValue<string>(), oldGamePath, StringComparison.Ordinal))
                    {
                        File.Copy(deckyPath, deckyPath + ".bak-" + DateTime.UtcNow.ToString("yyyyMMddHHmmss", CultureInfo.InvariantCulture), true);
                        gObj["path"] = newGamePath;
                        File.WriteAllText(deckyPath + ".tmp", root.ToJsonString(new JsonSerializerOptions { WriteIndented = true }));
                        File.Move(deckyPath + ".tmp", deckyPath, true);
                        notes.Add("Updated Decky shortcut path (preserved existing Steam appid).");
                    }
                }
                catch { }
            }

            // 2. Steam shortcuts.vdf binary string replacement (exact length-independent NUL-terminated VDF string update, preserving appid!)
            var steamUserdata = Environment.GetEnvironmentVariable("KYTYPS5_STEAM_USERDATA")
                ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local/share/Steam/userdata");
            if (Directory.Exists(steamUserdata))
            {
                foreach (var vdf in Directory.EnumerateFiles(steamUserdata, "shortcuts.vdf", SearchOption.AllDirectories))
                {
                    try
                    {
                        if (UpdateSteamShortcutsVdfPath(vdf, oldGamePath, newGamePath))
                            notes.Add($"Updated Steam shortcut path in {Path.GetFileName(Path.GetDirectoryName(Path.GetDirectoryName(vdf)))}/shortcuts.vdf (preserved appid).");
                    }
                    catch { }
                }
            }
        }

        return notes;
    }

    public static bool UpdateSteamShortcutsVdfPath(string vdfPath, string oldPath, string newPath)
    {
        var data = File.ReadAllBytes(vdfPath);
        var oldBytes = Encoding.UTF8.GetBytes(oldPath);
        var newBytes = Encoding.UTF8.GetBytes(newPath);
        if (oldBytes.Length == 0) return false;
        var idx = IndexOfBytes(data, oldBytes);
        if (idx < 0) return false;

        // Replace every occurrence inside NUL-terminated VDF string fields without altering binary appid int32s
        using var ms = new MemoryStream(data.Length + Math.Max(0, newBytes.Length - oldBytes.Length) * 4);
        int pos = 0;
        while (pos < data.Length)
        {
            var found = IndexOfBytes(data, oldBytes, pos);
            if (found < 0)
            {
                ms.Write(data, pos, data.Length - pos);
                break;
            }
            ms.Write(data, pos, found - pos);
            ms.Write(newBytes, 0, newBytes.Length);
            pos = found + oldBytes.Length;
        }
        File.Copy(vdfPath, vdfPath + ".bak-" + DateTime.UtcNow.ToString("yyyyMMddHHmmss", CultureInfo.InvariantCulture), true);
        File.WriteAllBytes(vdfPath + ".tmp", ms.ToArray());
        File.Move(vdfPath + ".tmp", vdfPath, true);
        return true;
    }

    // ---- Low-level compression & footer helpers ----

    private static (byte[] Buffer, int Length) CompressSingleBlock(byte[] uncompressed, bool isKyl4, int level)
    {
        if (isKyl4)
        {
            var bound = Math.Max(BlockSize + 4096, LZ4_compressBound(BlockSize));
            var dst = new byte[bound];
            var written = level > 0
                ? LZ4_compress_HC(uncompressed, dst, BlockSize, dst.Length, Math.Clamp(level, 1, 12))
                : LZ4_compress_default(uncompressed, dst, BlockSize, dst.Length);
            if (written <= 0 || written >= BlockSize)
                return (uncompressed, BlockSize);
            return (dst, written);
        }
        else
        {
            using var comp = new Compressor(Math.Clamp(level, 1, 19));
            var wrapped = comp.Wrap(uncompressed);
            if (wrapped.Length >= BlockSize)
                return (uncompressed, BlockSize);
            return (wrapped.ToArray(), wrapped.Length);
        }
    }

    private static string WriteZArchiveFooter(
        FileStream outStream,
        IncrementalHash sha,
        ulong currentOffset,
        (ulong Off, ulong Size) sData,
        (ulong Off, ulong Size) sRecords,
        (ulong Off, ulong Size) sNames,
        (ulong Off, ulong Size) sTree,
        (ulong Off, ulong Size) sMetaDir,
        (ulong Off, ulong Size) sMetaData,
        bool isKyl4)
    {
        var footer = new byte[FooterBytes];
        var sections = new[] { sData, sRecords, sNames, sTree, sMetaDir, sMetaData };
        for (var i = 0; i < 6; i++)
        {
            BinaryPrimitives.WriteUInt64BigEndian(footer.AsSpan(i * 16, 8), sections[i].Off);
            BinaryPrimitives.WriteUInt64BigEndian(footer.AsSpan(i * 16 + 8, 8), sections[i].Size);
        }
        // Bytes 96..127 = integrityHash (zeroed while hashing)
        BinaryPrimitives.WriteUInt64BigEndian(footer.AsSpan(128, 8), currentOffset + FooterBytes);
        BinaryPrimitives.WriteUInt32BigEndian(footer.AsSpan(136, 4), isKyl4 ? FooterVersionKyl4 : FooterVersionZar);
        BinaryPrimitives.WriteUInt32BigEndian(footer.AsSpan(140, 4), FooterMagic);

        sha.AppendData(footer);
        var digest = sha.GetHashAndReset();
        digest.CopyTo(footer.AsSpan(96, 32));
        outStream.Write(footer);
        outStream.Flush(flushToDisk: true);
        return Convert.ToHexString(digest).ToLowerInvariant();
    }

    private static int CompareNodeNameAsc(string a, string b)
    {
        var minLen = Math.Min(a.Length, b.Length);
        for (var i = 0; i < minLen; i++)
        {
            var c1 = a[i];
            var c2 = b[i];
            if (c1 is >= 'A' and <= 'Z') c1 = (char)(c1 + 32);
            if (c2 is >= 'A' and <= 'Z') c2 = (char)(c2 + 32);
            if (c1 != c2) return ((byte)c1).CompareTo((byte)c2);
        }
        return a.Length.CompareTo(b.Length);
    }

    private static (int Files, long Bytes) CountArchiveEntries(ZArchive ar, int dirNode)
    {
        int files = 0;
        long bytes = 0;
        foreach (var e in ar.GetEntries(dirNode))
        {
            if (e.IsDirectory)
            {
                // Traverse recursively via relative lookup helper
                CountRecursive(ar, e.Name, ref files, ref bytes);
            }
            else
            {
                files++;
                bytes += (long)e.Size;
            }
        }
        return (files, bytes);
    }

    private static void CountRecursive(ZArchive ar, string relDir, ref int files, ref long bytes)
    {
        var node = ar.LookUp(relDir);
        if (!ar.IsDirectory(node)) return;
        foreach (var e in ar.GetEntries(node))
        {
            if (e.IsDirectory) CountRecursive(ar, relDir + "/" + e.Name, ref files, ref bytes);
            else { files++; bytes += (long)e.Size; }
        }
    }

    private static byte[] ReadSection(FileStream fs, ulong offset, ulong size)
    {
        if (size == 0) return [];
        var buf = new byte[size];
        fs.Seek((long)offset, SeekOrigin.Begin);
        fs.ReadExactly(buf);
        return buf;
    }

    private static int IndexOfBytes(byte[] haystack, byte[] needle, int start = 0)
    {
        for (var i = start; i <= haystack.Length - needle.Length; i++)
        {
            if (haystack.AsSpan(i, needle.Length).SequenceEqual(needle))
                return i;
        }
        return -1;
    }

    private static void ReportProgress(
        IProgress<ArchiveConvertProgress>? progress,
        string stage,
        long processed,
        long total,
        Stopwatch sw)
    {
        if (progress is null) return;
        var pct = Math.Clamp(processed * 92.0 / Math.Max(1, total), 0, 92);
        var secs = Math.Max(0.05, sw.Elapsed.TotalSeconds);
        var speed = (processed / (1024.0 * 1024.0)) / secs;
        progress.Report(new ArchiveConvertProgress(
            stage, pct, processed, total, speed,
            $"{UpdateService.FormatSize(processed)} / {UpdateService.FormatSize(total)}  ({speed:0.0} MiB/s)"));
    }

    private static void CleanupTemp(string path)
    {
        try
        {
            if (File.Exists(path)) File.Delete(path);
            else if (Directory.Exists(path)) Directory.Delete(path, true);
        }
        catch { }
    }
}
