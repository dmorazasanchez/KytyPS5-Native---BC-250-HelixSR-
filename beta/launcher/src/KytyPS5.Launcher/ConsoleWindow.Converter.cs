using System.Globalization;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Threading;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private int _converterThreads = Math.Max(1, Environment.ProcessorCount / 2);
    private int _converterZstdLevel = 6;
    private int _converterLz4Level = 4; // LZ4 HC level 4 (0 = fast)
    private bool _converterUpdateSteam = true;
    private bool _converterBusy;

    private void AddConverterSettings(StackPanel content)
    {
        var selected = _settingsGame ?? Selected;
        var kyl4convFound = ArchiveConverter.IsKyl4ConvOnPath();

        // Info card
        var cardBox = new StackPanel { Spacing = 7 };
        cardBox.Children.Add(Text("Integrated ZAR / KYL4 Archive Converter", 19, "#F5F6FA", FontWeight.SemiBold));
        cardBox.Children.Add(Text(
            "Converts your own legal PS5 game dumps between Folder, ZArchive (.zar / Zstd), and KYL4 (.lz4 / fast LZ4) " +
            "using portable ZstdSharp + liblz4 with SHA-256 verification, atomic writes, and automatic profile/shortcut migration.",
            15, "#C9E6FF"));
        cardBox.Children.Add(Text(
            $"Selected game: {(selected is not null ? $"{selected.Name} ({selected.TitleId}) — {Path.GetFileName(selected.Path)}" : "None selected (browse any folder or archive below)")}",
            14, "#A7B9CE"));
        cardBox.Children.Add(Text(
            $"Engine: Portable ZArchive/KYL4 (MIT-0/MIT/BSD-2)  ·  CPU cap: {_converterThreads}/{Environment.ProcessorCount} threads  ·  kyl4conv on PATH: {(kyl4convFound ? "Yes" : "No (built-in engine active)")}",
            13, "#8AF0B8"));
        content.Children.Add(new Border
        {
            Background = Brush("#132336"),
            BorderBrush = Brush("#294566"),
            BorderThickness = new(1),
            CornerRadius = new(10),
            Padding = new(20, 16),
            Margin = new(0, 0, 0, 8),
            Child = cardBox,
        });

        AddUpdatesSectionHeading(content, "CONVERT SELECTED GAME");

        var selRow = Setting(
            selected is not null ? $"Convert {selected.Name}…" : "Select a game or folder to convert…",
            selected is not null ? (GameArchive.IsArchive(selected.Path) ? (selected.Path.EndsWith(".lz4", StringComparison.OrdinalIgnoreCase) ? "KYL4" : "ZAR/KYL4") : "Folder") : "Browse…",
            "Inspects free disk space, shows estimated output size, converts atomically, verifies SHA-256 + blocks, and preserves the original until verified.");
        selRow.Name = "ConvSelected";
        selRow.Click += (_, _) =>
        {
            if (selected is not null) ShowConvertTargetModal(selected.Path);
            else ShowBrowseConvertSourceModal();
        };
        content.Children.Add(selRow);

        var browseRow = Setting(
            "Browse any local game folder, .zar, or .lz4…",
            "Browse…",
            "Legal user-owned dumps only. Supports Folder → ZAR, Folder → KYL4, ZAR ↔ KYL4 (direct block transcode), and Extract → Folder.");
        browseRow.Name = "ConvBrowse";
        browseRow.Click += (_, _) => ShowBrowseConvertSourceModal();
        content.Children.Add(browseRow);

        AddUpdatesSectionHeading(content, "CONVERSION SETTINGS");

        var thrRow = Setting(
            "CPU thread limit",
            $"{_converterThreads} / {Environment.ProcessorCount}",
            "Caps background compression threads so the BC-250 desktop and audio stay responsive during large conversions.");
        thrRow.Name = "ConvThreads";
        void StepThreads(int dir)
        {
            _converterThreads = Math.Clamp(_converterThreads + dir, 1, Math.Max(1, Environment.ProcessorCount));
            UpdateRowValue(thrRow, $"{_converterThreads} / {Environment.ProcessorCount}");
        }
        thrRow.Click += (_, _) => StepThreads(1);
        _adjust[thrRow] = StepThreads;
        content.Children.Add(thrRow);

        var lz4Row = Setting(
            "KYL4 (LZ4) compression level",
            _converterLz4Level == 0 ? "0 (Fastest LZ4)" : $"HC {_converterLz4Level}",
            "0 = fastest LZ4; HC 1–12 improves size with identical ultra-fast LZ4 decompression speed on BC-250.");
        lz4Row.Name = "ConvLz4Level";
        void StepLz4(int dir)
        {
            _converterLz4Level = Math.Clamp(_converterLz4Level + dir, 0, 12);
            UpdateRowValue(lz4Row, _converterLz4Level == 0 ? "0 (Fastest LZ4)" : $"HC {_converterLz4Level}");
        }
        lz4Row.Click += (_, _) => StepLz4(1);
        _adjust[lz4Row] = StepLz4;
        content.Children.Add(lz4Row);

        var zstdRow = Setting(
            "ZArchive (.zar / Zstd) level",
            $"Level {_converterZstdLevel}",
            "Zstd level 1–19 (6 matches Exzap's standard ZArchive default; higher shrinks more slowly).");
        zstdRow.Name = "ConvZstdLevel";
        void StepZstd(int dir)
        {
            _converterZstdLevel = Math.Clamp(_converterZstdLevel + dir, 1, 19);
            UpdateRowValue(zstdRow, $"Level {_converterZstdLevel}");
        }
        zstdRow.Click += (_, _) => StepZstd(1);
        _adjust[zstdRow] = StepZstd;
        content.Children.Add(zstdRow);

        var steamRow = Setting(
            "Migrate profiles & Steam/Decky shortcuts",
            _converterUpdateSteam ? "On" : "Off",
            "Copies per-game profiles/graphics overrides to the new path hash and updates matching Steam/Decky shortcut paths while preserving appid.");
        steamRow.Name = "ConvMigrate";
        void FlipSteam(int _)
        {
            _converterUpdateSteam = !_converterUpdateSteam;
            UpdateRowValue(steamRow, _converterUpdateSteam ? "On" : "Off");
        }
        steamRow.Click += (_, _) => FlipSteam(1);
        _adjust[steamRow] = FlipSteam;
        content.Children.Add(steamRow);
    }

    private void ShowBrowseConvertSourceModal()
    {
        if (_converterBusy) return;
        BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), path =>
        {
            ShowConvertTargetModal(path);
        }, files: true);
    }

    private void ShowConvertTargetModal(string sourcePath)
    {
        if (_converterBusy) return;
        ArchiveInspectInfo info;
        try { info = ArchiveConverter.Inspect(sourcePath); }
        catch (Exception ex) { Message("Cannot inspect source", ex.Message); return; }

        var title = info.GameName ?? Path.GetFileName(info.SourcePath);
        var kindLabel = info.SourceKind switch { "kyl4" => "KYL4 (.lz4)", "zar" => "ZArchive (.zar Zstd)", _ => "Extracted Folder" };
        var parentDir = Path.GetDirectoryName(info.SourcePath) ?? ".";
        var baseName = info.SourceKind == "folder"
            ? Path.GetFileName(info.SourcePath)
            : Path.GetFileNameWithoutExtension(info.SourcePath);

        var desc =
            $"Source: {info.SourcePath}\n" +
            $"Detected: {kindLabel}  ·  {UpdateService.FormatSize(info.InputBytes)}  ·  {info.FileCount} file(s)\n" +
            $"Identity: {(info.TitleId ?? "Unknown Title ID")}  ·  Version {(info.ContentVersion ?? "?")}\n" +
            "Original files are preserved by default until conversion & SHA-256 verification succeed.";

        var stack = BeginModal($"Convert {title}", desc);
        var buttons = new List<(string Label, Action Handler)>();

        if (info.SourceKind != "kyl4")
        {
            var outKyl4 = Path.Combine(parentDir, baseName + ".lz4");
            var est = ArchiveConverter.EstimateSpace(info, ArchiveTargetFormat.Kyl4Lz4, outKyl4);
            buttons.Add(($"→ KYL4 (.lz4)  ~{UpdateService.FormatSize(est.EstimatedOutputBytes)} (Free: {UpdateService.FormatSize(est.AvailableFreeBytes)})",
                () => ConfirmConvertExecution(info, outKyl4, ArchiveTargetFormat.Kyl4Lz4, est)));
        }
        if (info.SourceKind != "zar")
        {
            var outZar = Path.Combine(parentDir, baseName + ".zar");
            var est = ArchiveConverter.EstimateSpace(info, ArchiveTargetFormat.ZarZstd, outZar);
            buttons.Add(($"→ ZArchive (.zar Zstd)  ~{UpdateService.FormatSize(est.EstimatedOutputBytes)} (Free: {UpdateService.FormatSize(est.AvailableFreeBytes)})",
                () => ConfirmConvertExecution(info, outZar, ArchiveTargetFormat.ZarZstd, est)));
        }
        if (info.SourceKind != "folder")
        {
            var outDir = Path.Combine(parentDir, baseName + "-extracted");
            var est = ArchiveConverter.EstimateSpace(info, ArchiveTargetFormat.Folder, outDir);
            buttons.Add(($"→ Extract to Folder  ~{UpdateService.FormatSize(est.EstimatedOutputBytes)} (Free: {UpdateService.FormatSize(est.AvailableFreeBytes)})",
                () => ConfirmConvertExecution(info, outDir, ArchiveTargetFormat.Folder, est)));
        }

        foreach (var b in buttons) ModalButtons(stack, b);
        ModalButtons(stack, ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void ConfirmConvertExecution(ArchiveInspectInfo info, string outputPath, ArchiveTargetFormat target, ArchiveSpaceEstimate est)
    {
        if (!est.Sufficient)
        {
            Message("Insufficient disk space",
                $"Estimated space required: {UpdateService.FormatSize(est.RequiredFreeBytes)}\n" +
                $"Available on target volume: {UpdateService.FormatSize(est.AvailableFreeBytes)}\n\n" +
                "Free up space before converting.");
            return;
        }
        if (File.Exists(outputPath) || Directory.Exists(outputPath))
        {
            Message("Destination already exists", $"Refusing to overwrite existing path:\n{outputPath}");
            return;
        }

        var level = target == ArchiveTargetFormat.Kyl4Lz4 ? _converterLz4Level : _converterZstdLevel;
        var summary =
            $"Source: {info.SourcePath}\n" +
            $"Output: {outputPath}\n" +
            $"Threads: {_converterThreads}  ·  Verify SHA-256 & blocks: Yes  ·  Keep original: Yes (safe default)";
        Confirm("Start verified archive conversion?", summary, "Start conversion", () =>
            RunArchiveConvertInteractive(new ArchiveConvertOptions(
                info.SourcePath, outputPath, target, level, _converterThreads,
                VerifyAfterWrite: true,
                MigrateIdentity: true,
                UpdateSteamShortcuts: _converterUpdateSteam,
                DeleteSourceAfterVerify: false)));
    }

    private async void RunArchiveConvertInteractive(ArchiveConvertOptions options)
    {
        if (_converterBusy) return;
        _converterBusy = true;
        using var cts = new CancellationTokenSource();
        var modal = BeginProgressModal("Converting archive", $"Writing {Path.GetFileName(options.OutputPath)}…", cts);
        try
        {
            var progress = new Progress<ArchiveConvertProgress>(p =>
            {
                modal.Apply(new UpdateProgressEvent("progress", p.Stage, p.Percent, p.Message, p.BytesProcessed, p.TotalBytes, null));
            });
            var result = await ArchiveConverter.ConvertAsync(options, progress, cts.Token);
            if (_closing) return;
            CloseModal();
            if (!result.Ok)
            {
                Message("Archive conversion failed", result.Error ?? "Unknown error.");
                return;
            }
            await ReloadLibrary();
            var ratio = result.InputBytes > 0 ? result.OutputBytes * 100.0 / result.InputBytes : 100.0;
            var notesText = result.MigrationNotes.Count > 0 ? "\n\n" + string.Join("\n", result.MigrationNotes.Select(n => "• " + n)) : "";
            var shaLine = result.IntegritySha256 is not null ? $"\nSHA-256: {result.IntegritySha256[..16]}…" : "";
            Message("Conversion complete & verified",
                $"Output: {result.OutputPath}\n" +
                $"Size: {UpdateService.FormatSize(result.InputBytes)} → {UpdateService.FormatSize(result.OutputBytes)} ({ratio.ToString("0.0", CultureInfo.InvariantCulture)}%)" +
                shaLine + notesText);
        }
        finally
        {
            _converterBusy = false;
        }
    }
}
