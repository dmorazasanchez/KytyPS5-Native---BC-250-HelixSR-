using Avalonia.Controls;
using Avalonia.Media;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private bool _patchCheckBusy;
    private int _lastExitCode;

    private void AddRecoverySettings(StackPanel content)
    {
        var game = _settingsGame ?? Selected;

        var box = new StackPanel { Spacing = 7 };
        box.Children.Add(Text("Trusted Patch Updates & Safe Recovery", 19, "#F5F6FA", FontWeight.SemiBold));
        box.Children.Add(Text(
            game is not null
                ? $"Selected game: {game.Name} ({game.TitleId} · Version {game.Version})"
                : "No game selected. Select a game from Home or Library to check trusted patches or run Safe Launch.",
            15, "#C9E6FF"));
        box.Children.Add(Text(
            "Patches are fetched ONLY from reviewed allowlisted text/JSON sources (HEN-Cheats-Collection / KytyPS5-Modules), " +
            "validated against Title ID, contentVersion & optional eboot.bin SHA-256, installed with new mods disabled until enabled, and backed up for rollback.",
            13, "#9BB0C9"));
        content.Children.Add(new Border
        {
            Background = Brush("#132336"),
            BorderBrush = Brush("#294566"),
            BorderThickness = new(1),
            CornerRadius = new(10),
            Padding = new(20, 16),
            Margin = new(0, 0, 0, 8),
            Child = box,
        });

        AddUpdatesSectionHeading(content, "AUTOMATIC PATCH UPDATES (TRUSTED SOURCES)");

        var checkPatchRow = Setting(
            "Check trusted upstream patches",
            game is null ? "Select a game" : (_patchCheckBusy ? "Checking…" : "Check now"),
            "Checks reviewed upstream patch indexes for exact Title ID & version matches, previews provenance & diff, preserves your toggles, and keeps new mods off until enabled.");
        checkPatchRow.Name = "PatchCheckNow";
        checkPatchRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            RunPatchCheckInteractive(game);
        };
        content.Children.Add(checkPatchRow);

        var backups = game is not null ? PatchUpdater.ListBackups(game.TitleId, game.Version) : [];
        var patchRbRow = Setting(
            "Roll back previous patch version",
            backups.Count > 0 ? $"{backups.Count} backup(s)" : "No backups",
            "Restores a timestamped patch backup from _Patches/.backup/ without touching saves.");
        patchRbRow.Name = "PatchRollback";
        patchRbRow.Click += (_, _) =>
        {
            if (game is null || backups.Count == 0) { Message("No patch backups", "No previous patch backup exists for this game/version."); return; }
            ShowPatchRollbackModal(game, backups);
        };
        content.Children.Add(patchRbRow);

        AddUpdatesSectionHeading(content, "CRASH DIAGNOSIS & SAFE RECOVERY");

        var diagRow = Setting(
            "Diagnose latest session log",
            File.Exists(_logFile) ? $"Inspect ({Path.GetFileName(_logFile)})" : "Check logs",
            "Parses session logs, GPU watchdog gpu-fault.txt, KFD/OOM/Helix errors, and displays evidence-based recovery steps.");
        diagRow.Name = "RecDiagnose";
        diagRow.Click += (_, _) =>
        {
            var latestLog = File.Exists(_logFile) ? _logFile : FindLatestSessionLog();
            ShowCrashDiagnosisModal(game, _lastExitCode, latestLog);
        };
        content.Children.Add(diagRow);

        var safeRow = Setting(
            "Per-game Safe Launch (single-shot)",
            game is not null ? "Launch safely" : "Select a game",
            "Launches once with upscaler=game, framegen=off, no cheats, and no graphics/KFD overrides — your saved profile is NOT modified.");
        safeRow.Name = "RecSafeLaunch";
        safeRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            Confirm($"Safe Launch {game.Name}?",
                "Runs a single clean session (game upscaler, FrameGen off, cheats & graphics overrides disabled) without altering your saved settings.",
                "Safe Launch now",
                () => Launch(game, activity: null, safeLaunch: true));
        };
        content.Children.Add(safeRow);

        var snapRow = Setting(
            "Snapshot current per-game profile",
            game is not null ? "Save backup" : "Select a game",
            "Saves a timestamped backup of this game's profile and graphics overrides for one-click rollback.");
        snapRow.Name = "RecProfileSnapshot";
        snapRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var saved = CrashDiagnostics.SnapshotProfile(game.TitleId, game.Path);
            _saveStatus.Text = saved is not null ? $"✓  Profile snapshot saved: {Path.GetFileName(saved)}" : "No custom profile exists yet to snapshot.";
        };
        content.Children.Add(snapRow);

        var profRbRow = Setting(
            "Roll back last per-game profile backup",
            "Restore backup",
            "Restores the most recent profile and graphics override snapshot for this game.");
        profRbRow.Name = "RecProfileRollback";
        profRbRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var (ok, msg) = CrashDiagnostics.RollbackLastProfile(game.TitleId, game.Path);
            _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
            if (!ok) Message("Profile rollback", msg);
        };
        content.Children.Add(profRbRow);

        AddUpdatesSectionHeading(content, "SAVE BACKUP & SANITIZED PROFILE SHARE (LOCAL ONLY)");

        var saveBakRow = Setting(
            "Back up game saves now",
            game is not null ? $"{SaveAndProfileTools.ListSaveBackups(game.TitleId).Count} backup(s)" : "Select a game",
            "Creates a SHA-256 verified local zip snapshot of _SaveData/<TitleId> under your local save-backups folder.");
        saveBakRow.Name = "RecSaveBackup";
        saveBakRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var (ok, msg, _) = SaveAndProfileTools.CreateSaveBackup(game);
            _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
            Message(ok ? "Save backup created" : "Save backup", msg);
            if (ok && _page == "settings") SetCategory(_category);
        };
        content.Children.Add(saveBakRow);

        var saveResRow = Setting(
            "Restore game save backup…",
            "Restore…",
            "Verifies backup SHA-256 and automatically snapshots current saves (pre-restore) before restoring atomically.");
        saveResRow.Name = "RecSaveRestore";
        saveResRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var list = SaveAndProfileTools.ListSaveBackups(game.TitleId);
            if (list.Count == 0) { Message("No save backups", $"No save backups exist for {game.TitleId}."); return; }
            var st = BeginModal($"Restore saves for {game.Name}", "A pre-restore backup of your current saves is created automatically first.");
            var entries = new StackPanel { Spacing = 8 };
            foreach (var b in list.Take(10))
            {
                var item = b;
                var btn = Button($"{Path.GetFileName(item.ZipPath)}  ·  {UpdateService.FormatSize(item.TotalBytes)}", () =>
                {
                    CloseModal();
                    var (ok, msg) = SaveAndProfileTools.RestoreSaveBackup(game, item);
                    Message(ok ? "Saves restored" : "Save restore failed", msg);
                });
                btn.MinHeight = 52;
                entries.Children.Add(btn);
                _modalRows.Add([btn]);
            }
            st.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 380 });
            ModalButtons(st, ("Cancel", CloseModal));
            Focus(_modalRows[0][0]);
        };
        content.Children.Add(saveResRow);

        var expProfRow = Setting(
            "Export sanitized local profile (.kyty-profile.json)",
            "Export…",
            "Exports tuning & graphics settings with personal/game paths stripped. Saved locally only — never uploaded.");
        expProfRow.Name = "RecProfileExport";
        expProfRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var outDir = Path.Combine(CrashDiagnostics.StateRoot, "exported-profiles");
            var outFile = Path.Combine(outDir, $"{game.TitleId}-{game.Version}.kyty-profile.json");
            var (ok, msg, _) = SaveAndProfileTools.ExportSanitizedProfile(game, outFile);
            Message(ok ? "Sanitized profile exported" : "Export failed", msg);
        };
        content.Children.Add(expProfRow);

        var impProfRow = Setting(
            "Import sanitized profile (.kyty-profile.json)…",
            "Import…",
            "Validates exact Title ID and game version, backs up your current profile first, and imports tuning locally.");
        impProfRow.Name = "RecProfileImport";
        impProfRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            BrowseFolder(Path.Combine(CrashDiagnostics.StateRoot, "exported-profiles"), path =>
            {
                var (ok, msg) = SaveAndProfileTools.ImportSanitizedProfile(game, path);
                Message(ok ? "Profile imported" : "Import rejected", msg);
            }, files: true);
        };
        content.Children.Add(impProfRow);
    }

    private async void RunPatchCheckInteractive(Game game)
    {
        if (_patchCheckBusy) return;
        _patchCheckBusy = true;
        using var cts = new CancellationTokenSource();
        var modal = BeginProgressModal("Checking trusted patch sources",
            $"Querying allowlisted repositories for {game.Name} ({game.TitleId} {game.Version})…", cts);
        try
        {
            var (candidates, errors) = await PatchUpdater.CheckForGameAsync(game, ct: cts.Token);
            if (_closing) return;
            CloseModal();
            if (candidates.Count == 0)
            {
                var errNote = errors.Count > 0 ? "\n\nSource notes:\n" + string.Join("\n", errors.Take(4)) : "";
                Message("No matching patches found",
                    $"No verified patches matched exact Title ID {game.TitleId} and version {game.Version}.{errNote}");
                return;
            }
            ShowPatchCandidatesModal(game, candidates);
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        finally
        {
            _patchCheckBusy = false;
        }
    }

    private void ShowPatchCandidatesModal(Game game, List<RemotePatchCandidate> candidates)
    {
        var stack = BeginModal($"Trusted patches for {game.Name}",
            $"Found {candidates.Count} exact match(es) for {game.TitleId} v{game.Version}. Choose one to inspect provenance & preview diff before applying.");
        var entries = new StackPanel { Spacing = 8 };
        foreach (var cand in candidates)
        {
            var c = cand;
            var btn = Button($"{c.SourceName}   ·   {c.ModCount} mod(s)   ·   {c.FileName}", () =>
            {
                CloseModal();
                ShowPatchPreviewModal(game, c);
            });
            btn.MinHeight = 56;
            entries.Children.Add(btn);
            _modalRows.Add([btn]);
        }
        stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 420 });
        ModalButtons(stack, ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void ShowPatchPreviewModal(Game game, RemotePatchCandidate candidate)
    {
        var prev = PatchUpdater.BuildPreview(game, candidate);
        var lines = new List<string>
        {
            $"Source: {candidate.SourceName}",
            $"URL: {candidate.SourceUrl}",
            $"Patch SHA-256: {candidate.PatchSha256}",
            $"Target: {candidate.TitleId}  ·  Version {candidate.Version}  ·  Process {candidate.Process}",
            $"Executable SHA-256 check: {prev.ExecutableSha256Status.ToUpperInvariant()}" +
                (prev.ActualExecutableSha256 is not null ? $" ({prev.ActualExecutableSha256[..16]}…)" : ""),
            candidate.Credits is not null ? $"Credits: {candidate.Credits}" : "",
            "",
            $"New mods ({prev.NewMods.Count} — installed DISABLED until you enable them): " +
                (prev.NewMods.Count > 0 ? string.Join(", ", prev.NewMods.Take(12)) : "None"),
            $"Updated mods ({prev.UpdatedMods.Count} — your current On/Off toggles preserved): " +
                (prev.UpdatedMods.Count > 0 ? string.Join(", ", prev.UpdatedMods.Take(12)) : "None"),
            $"Preserved local custom mods ({prev.PreservedUserMods.Count}): " +
                (prev.PreservedUserMods.Count > 0 ? string.Join(", ", prev.PreservedUserMods.Take(8)) : "None"),
        };
        if (!prev.SafeToApply)
            lines.Add("\nBLOCKED: " + prev.BlockReason);

        var stack = BeginModal("Patch preview & provenance", "Review provenance and changes before installing. Previous patch is backed up automatically.");
        var box = new TextBox
        {
            Text = string.Join('\n', lines.Where(l => l is not null)),
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            FontFamily = FontFamily.Parse("monospace"),
            FontSize = 14,
            Height = 400,
        };
        stack.Children.Add(box);
        if (prev.SafeToApply)
        {
            ModalButtons(stack,
                ("Install (new mods Off — Recommended)", () =>
                {
                    CloseModal();
                    var res = PatchUpdater.ApplyUpdate(game, candidate, enableNewMods: false);
                    Message(res.Ok ? "Patch installed" : "Patch install failed", res.Message);
                    if (res.Ok && _page == "settings") SetCategory(_category);
                }),
                ("Cancel", CloseModal));
        }
        else
        {
            ModalButtons(stack, ("Close (Blocked)", CloseModal));
        }
        Focus(_modalRows[0][0]);
    }

    private void ShowPatchRollbackModal(Game game, List<string> backups)
    {
        var stack = BeginModal("Roll back patch backup", $"Choose a timestamped backup for {game.TitleId} {game.Version}:");
        var entries = new StackPanel { Spacing = 8 };
        foreach (var b in backups.Take(10))
        {
            var backupPath = b;
            var btn = Button(Path.GetFileName(backupPath), () =>
            {
                CloseModal();
                var (ok, msg) = PatchUpdater.RollbackPatch(backupPath, game.TitleId, game.Version);
                Message(ok ? "Patch rolled back" : "Rollback failed", msg);
            });
            btn.MinHeight = 52;
            entries.Children.Add(btn);
            _modalRows.Add([btn]);
        }
        stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 380 });
        ModalButtons(stack, ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void ShowCrashDiagnosisModal(Game? game, int exitCode, string? logFile)
    {
        _lastExitCode = exitCode;
        var diag = CrashDiagnostics.Analyze(exitCode, logFile);
        var lines = new List<string>
        {
            $"{diag.Title}  (Exit code: {diag.ExitCode})",
            diag.Summary,
            "",
            "--- Matched Evidence ---",
        };
        foreach (var ev in diag.EvidenceLines) lines.Add("  • " + ev);
        lines.Add("");
        lines.Add("--- Evidence-Based Suggestions ---");
        foreach (var sug in diag.Suggestions) lines.Add("  → " + sug);
        if (!string.IsNullOrEmpty(logFile))
        {
            lines.Add("");
            lines.Add("Log file: " + logFile);
        }

        var stack = BeginModal("Crash Diagnosis & Safe Recovery",
            "Only matched log/fault evidence is reported — no guessed root causes or automatic uploads.");
        var box = new TextBox
        {
            Text = string.Join('\n', lines),
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            FontFamily = FontFamily.Parse("monospace"),
            FontSize = 14,
            Height = 390,
        };
        stack.Children.Add(box);

        var row1 = new List<(string, Action)>();
        if (game is not null)
            row1.Add(("Safe Launch (1-shot)", () => { CloseModal(); Launch(game, activity: null, safeLaunch: true); }));
        row1.Add(("Export redacted report", () =>
        {
            var reportPath = CrashDiagnostics.ExportRedactedReport(game, diag, logFile);
            CloseModal();
            Message("Redacted report saved locally",
                $"Saved locally (never uploaded):\n{reportPath}\n\nHome directory, username, and game paths have been redacted.");
        }));
        ModalButtons(stack, [.. row1]);

        var row2 = new List<(string, Action)>();
        if (game is not null)
            row2.Add(("Roll back last profile", () =>
            {
                var (ok, msg) = CrashDiagnostics.RollbackLastProfile(game.TitleId, game.Path);
                CloseModal();
                Message(ok ? "Profile restored" : "No backup found", msg);
            }));
        row2.Add(("Open Hardware Centre", () => { CloseModal(); ShowSettings(null, "Hardware"); }));
        row2.Add(("Close", CloseModal));
        ModalButtons(stack, [.. row2]);
        Focus(_modalRows[0][0]);
    }

    private static string? FindLatestSessionLog()
    {
        var logDir = Path.Combine(CrashDiagnostics.StateRoot, "logs");
        if (!Directory.Exists(logDir)) return null;
        return Directory.EnumerateFiles(logDir, "*.log")
            .OrderByDescending(File.GetLastWriteTimeUtc)
            .FirstOrDefault();
    }
}
