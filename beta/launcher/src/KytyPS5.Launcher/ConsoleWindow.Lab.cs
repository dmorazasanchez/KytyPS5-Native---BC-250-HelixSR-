using System.Globalization;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Media.Imaging;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private string? _labRunAPath;
    private string? _labRunBPath;

    private void AddLabSettings(StackPanel content)
    {
        var game = _settingsGame ?? Selected;
        var runs = game is not null ? GraphicsLab.ListRuns(game.TitleId) : [];
        var latestTrace = game is not null ? GraphicsLab.FindLatestTraceForGame(game.TitleId) : null;
        var latestSummary = latestTrace is not null ? AutoTune.ParseTrace(latestTrace) : null;

        // Keep selection valid if runs exist
        if (runs.Count >= 1 && (_labRunAPath is null || !runs.Any(r => r.DirectoryPath == _labRunAPath)))
            _labRunAPath = runs[0].DirectoryPath;
        if (runs.Count >= 2 && (_labRunBPath is null || !runs.Any(r => r.DirectoryPath == _labRunBPath)))
            _labRunBPath = runs[1].DirectoryPath;

        var box = new StackPanel { Spacing = 7 };
        box.Children.Add(Text("BC-250 AutoTune & Graphics Lab", 19, "#F5F6FA", FontWeight.SemiBold));
        box.Children.Add(Text(
            game is not null
                ? $"Selected game: {game.Name} ({game.TitleId} · v{game.Version})   ·   {runs.Count} saved Lab run(s)"
                : "No game selected. Select a game from Home or Library to capture traces, run AutoTune, or compare A/B runs.",
            15, "#C9E6FF"));
        if (latestSummary is not null)
        {
            var rfps = latestSummary.RenderedFpsMedian is { } r ? FormattableString.Invariant($"{r:0.0} rendered FPS") : "N/A FPS";
            var dfps = latestSummary.DisplayedFpsMedian is { } d ? FormattableString.Invariant($" / {d:0.0} displayed") : "";
            var p95 = latestSummary.P95Ms is { } p ? FormattableString.Invariant($" · p95 {p:0.0} ms") : "";
            var gtt = latestSummary.PeakGttMiB is { } g ? FormattableString.Invariant($" · Peak GTT {g / 1024.0:0.00} GiB") : "";
            box.Children.Add(Text(
                FormattableString.Invariant($"Latest trace: {Path.GetFileName(latestSummary.SourcePath)} ({latestSummary.SampleCount} samples, {latestSummary.DurationSeconds:0.0}s) — {rfps}{dfps}{p95}{gtt}"),
                14, "#B8E6C8"));
        }
        else
        {
            box.Children.Add(Text(
                "No measured trace recorded yet. AutoTune strictly requires >= 10 measured samples and never invents settings, changes clocks, or auto-uploads data.",
                13, "#9BB0C9"));
        }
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

        AddUpdatesSectionHeading(content, "BC-250 GAME-SPECIFIC AUTOTUNE (MEASURED & REVERSIBLE)");

        var captureRow = Setting(
            "Launch with measured telemetry capture",
            game is not null ? "Record trace" : "Select a game",
            "Single-shot opt-in 1 Hz CSV telemetry + frametime capture into Graphics Lab for AutoTune and A/B comparison. Zero background telemetry when off.");
        captureRow.Name = "LabCaptureLaunch";
        captureRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var (runDir, telCsv, ftCsv) = GraphicsLab.PrepareCaptureSession(game, "measured");
            var extra = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                ["KYTY_TELEMETRY_LOG"] = telCsv,
                ["KYTY_FRAME_TIMES"] = ftCsv,
            };
            _saveStatus.Text = $"Recording opt-in trace to {Path.GetFileName(runDir)}";
            Launch(game, activity: null, safeLaunch: false, extraEnv: extra);
        };
        content.Children.Add(captureRow);

        var analyzeRow = Setting(
            "Analyze latest trace (AutoTune)",
            latestSummary is not null ? $"{latestSummary.SampleCount} samples" : "Browse CSV…",
            "Evaluates measured FPS, frametime percentiles, GTT/RAM pressure, VA waits, and Helix/FG cost to propose conservative reversible tweaks.");
        analyzeRow.Name = "LabAutoTuneAnalyze";
        analyzeRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            if (latestSummary is not null)
                ShowAutoTuneModal(game, latestSummary);
            else
                BrowseFolder(CrashDiagnostics.StateRoot, path =>
                {
                    var parsed = AutoTune.ParseTrace(path);
                    ShowAutoTuneModal(game, parsed);
                }, files: true);
        };
        content.Children.Add(analyzeRow);

        var browseTraceRow = Setting(
            "Analyze specific trace CSV…",
            "Choose file",
            "Load any local KYTY_TELEMETRY_LOG or frametimes.csv file to preview AutoTune recommendations.");
        browseTraceRow.Name = "LabAutoTuneBrowse";
        browseTraceRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var startDir = Directory.Exists(GraphicsLab.GameDir(game.TitleId))
                ? GraphicsLab.GameDir(game.TitleId)
                : CrashDiagnostics.StateRoot;
            BrowseFolder(startDir, path => ShowAutoTuneModal(game, AutoTune.ParseTrace(path)), files: true);
        };
        content.Children.Add(browseTraceRow);

        var presetRow = Setting(
            "Apply BC-250 performance / fidelity preset",
            "Fidelity · Balanced · Perf",
            "Preview and apply a conservative, game-aware BC-250 preset with automatic profile snapshot for one-click rollback.");
        presetRow.Name = "LabPresetSelect";
        presetRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            ShowPresetPickerModal(game);
        };
        content.Children.Add(presetRow);

        var revertRow = Setting(
            "Revert last AutoTune / preset change",
            "Roll back",
            "Restores the exact per-game profile snapshot saved automatically before AutoTune or a preset was applied.");
        revertRow.Name = "LabAutoTuneRevert";
        revertRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            var (ok, msg) = AutoTune.RevertLast(game);
            _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
            if (ok) _values = KytyBridge.Load(game.TitleId, game.Path);
            Message(ok ? "AutoTune reverted" : "Nothing to revert", msg);
        };
        content.Children.Add(revertRow);

        AddUpdatesSectionHeading(content, "GRAPHICS LAB (SCREENSHOT & FRAMETIME A/B COMPARISON)");

        var runA = runs.FirstOrDefault(r => r.DirectoryPath == _labRunAPath);
        var runB = runs.FirstOrDefault(r => r.DirectoryPath == _labRunBPath);

        var pickARow = Setting(
            "Baseline Run A",
            runA is not null ? runA.Label : (runs.Count > 0 ? "Select…" : "No runs yet"),
            runA is not null
                ? FormatLabRunSubtitle(runA)
                : "Record two sessions or import CSV/screenshot captures to compare Native vs Helix/FG or settings changes.");
        pickARow.Name = "LabPickRunA";
        pickARow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            ShowLabRunPicker(game, runs, isRunA: true);
        };
        content.Children.Add(pickARow);

        var pickBRow = Setting(
            "Candidate Run B",
            runB is not null ? runB.Label : (runs.Count > 0 ? "Select…" : "No runs yet"),
            runB is not null
                ? FormatLabRunSubtitle(runB)
                : "Pick a second run to compare frametime percentiles, GTT memory, GPU cost, settings diff, and screenshots.");
        pickBRow.Name = "LabPickRunB";
        pickBRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            ShowLabRunPicker(game, runs, isRunA: false);
        };
        content.Children.Add(pickBRow);

        var attachRow = Setting(
            "Attach screenshot to Run A or Run B…",
            "Choose image",
            "Attach a captured PNG/JPG screenshot to a Lab run for side-by-side / A-B toggle visual inspection.");
        attachRow.Name = "LabAttachShot";
        attachRow.Click += (_, _) =>
        {
            if (game is null || (runA is null && runB is null))
            {
                Message("No Lab run selected", "Capture or import at least one Graphics Lab run first.");
                return;
            }
            var target = runB ?? runA!;
            BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), path =>
            {
                var (ok, msg) = GraphicsLab.AttachScreenshot(target, path);
                Message(ok ? "Screenshot attached" : "Attach failed", msg);
                if (ok && _page == "settings") SetCategory(_category);
            }, files: true);
        };
        content.Children.Add(attachRow);

        var importRow = Setting(
            "Import external trace CSV into Graphics Lab…",
            "Import CSV",
            "Copies a local telemetry or frametimes CSV into this game's Graphics Lab store for A/B comparison.");
        importRow.Name = "LabImportCsv";
        importRow.Click += (_, _) =>
        {
            if (game is null) { Message("No game selected", "Select a game first."); return; }
            BrowseFolder(CrashDiagnostics.StateRoot, path =>
            {
                var saved = GraphicsLab.SaveImportedRun(
                    game.TitleId, game.Name, game.Version,
                    Path.GetFileNameWithoutExtension(path), path, null,
                    KytyBridge.Load(game.TitleId, game.Path));
                Message(saved is not null ? "Run imported" : "Import failed",
                    saved is not null ? $"Imported {saved.Label} into Graphics Lab." : "Could not import selected file.");
                if (saved is not null && _page == "settings") SetCategory(_category);
            }, files: true);
        };
        content.Children.Add(importRow);

        var compareRow = Setting(
            "Open Graphics Lab A/B Comparison",
            runA is not null && runB is not null ? "Compare A vs B" : "Need 2 runs",
            "Opens side-by-side screenshot viewer (Side-by-Side / A / B toggle), measured frametime & memory deltas, and settings diff.");
        compareRow.Name = "LabOpenCompare";
        compareRow.Click += (_, _) =>
        {
            if (runA is null || runB is null)
            {
                Message("Select two runs", "Select both Baseline Run A and Candidate Run B (or import/capture two sessions) to compare.");
                return;
            }
            ShowLabComparisonModal(GraphicsLab.Compare(runA, runB), viewMode: "split");
        };
        content.Children.Add(compareRow);
    }

    private static string FormatLabRunSubtitle(LabRun run)
    {
        var parts = new List<string>();
        if (run.Trace is { } t)
        {
            if (t.RenderedFpsMedian is { } r) parts.Add(FormattableString.Invariant($"{r:0.0} rendered FPS"));
            if (t.DisplayedFpsMedian is { } d) parts.Add(FormattableString.Invariant($"{d:0.0} displayed FPS"));
            if (t.P95Ms is { } p95) parts.Add(FormattableString.Invariant($"p95 {p95:0.0} ms"));
            if (t.PeakGttMiB is { } gtt) parts.Add(FormattableString.Invariant($"GTT {gtt / 1024.0:0.00} GiB"));
        }
        else parts.Add("no trace");
        parts.Add(run.ScreenshotPath is not null ? "screenshot attached" : "no screenshot");
        return string.Join("  ·  ", parts);
    }

    private void ShowAutoTuneModal(Game game, MeasuredTraceSummary? trace)
    {
        var current = KytyBridge.Load(game.TitleId, game.Path);
        HardwareSnapshot? hw = null;
        try { hw = HardwareCentre.Probe(); } catch { }
        var rec = AutoTune.Analyze(game, current, trace, hw);

        var stack = BeginModal($"BC-250 AutoTune — {game.Name}", rec.Summary);
        var body = new StackPanel { Spacing = 10 };

        if (rec.Trace is { } t)
        {
            var stats = new List<string>
            {
                FormattableString.Invariant($"Source: {Path.GetFileName(t.SourcePath)} ({t.SourceFormat}, {t.SampleCount} samples, {t.DurationSeconds:0.0}s)"),
                $"Rendered FPS: {(t.RenderedFpsMedian?.ToString("0.0", CultureInfo.InvariantCulture) ?? "N/A")} median"
                    + (t.DisplayedFpsMedian is { } df ? FormattableString.Invariant($"   ·   Displayed FPS: {df:0.0}") : "")
                    + (t.P50Ms is { } p50 ? FormattableString.Invariant($"   ·   p50 {p50:0.0} ms") : "")
                    + (t.P95Ms is { } p95 ? FormattableString.Invariant($" / p95 {p95:0.0} ms") : "")
                    + (t.P99Ms is { } p99 ? FormattableString.Invariant($" / p99 {p99:0.0} ms") : ""),
            };
            if (t.PeakGttMiB is not null || t.PeakVramMiB is not null || t.PeakMemStallPct is not null)
            {
                stats.Add(
                    $"Memory peaks: GTT {(t.PeakGttMiB is { } g ? FormattableString.Invariant($"{g / 1024.0:0.00} GiB") : "N/A")}" +
                    $"  ·  VRAM {(t.PeakVramMiB is { } v ? FormattableString.Invariant($"{v:0} MiB") : "N/A")}" +
                    $"  ·  PSI stall {(t.PeakMemStallPct is { } s ? FormattableString.Invariant($"{s:0.0}%") : "N/A")}");
            }
            if (t.MeanHlxGpuMs is not null || t.MeanFgGpuMs is not null || t.MeanVaWaitMsPerS is not null)
            {
                stats.Add(
                    $"Timings: HelixSR {(t.MeanHlxGpuMs is { } h ? FormattableString.Invariant($"{h:0.00} ms") : "N/A")}" +
                    $"  ·  FG {(t.MeanFgGpuMs is { } f ? FormattableString.Invariant($"{f:0.00} ms") : "N/A")}" +
                    $"  ·  VA wait {(t.MeanVaWaitMsPerS is { } vw ? FormattableString.Invariant($"{vw:0.0} ms/s") : "N/A")}");
            }
            body.Children.Add(Note(string.Join("\n", stats)));
        }

        if (rec.ProposedChanges.Count > 0)
        {
            body.Children.Add(Text("Proposed reversible profile changes:", 19, "#BBDFFF", FontWeight.SemiBold));
            foreach (var c in rec.ProposedChanges)
            {
                var tag = c.Optional ? " [optional]" : "";
                body.Children.Add(Text(
                    $"• {c.Label}{tag}:  {c.CurrentValue}  →  {c.ProposedValue}\n   Evidence: {c.Evidence}",
                    15, "#DCE8F6"));
            }
        }

        if (rec.SystemAdvisories.Count > 0)
        {
            body.Children.Add(Text("Read-only system doctor notes (never modified automatically):", 17, "#FFD79A", FontWeight.SemiBold));
            foreach (var adv in rec.SystemAdvisories)
                body.Children.Add(Text("• " + adv, 14, "#FFE7BD"));
        }

        stack.Children.Add(new ScrollViewer { Content = body, MaxHeight = 460 });

        var actions = new List<(string, Action)> { ("Close", CloseModal) };
        var required = rec.ProposedChanges.Where(c => !c.Optional).ToList();
        if (required.Count > 0)
        {
            actions.Add(($"Apply {required.Count} recommended (with backup)", () =>
            {
                CloseModal();
                var (ok, msg, _) = AutoTune.ApplyChanges(game, rec.ProposedChanges, includeOptional: false);
                if (ok) _values = KytyBridge.Load(game.TitleId, game.Path);
                _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
                Message(ok ? "AutoTune applied" : "AutoTune", msg);
            }));
        }
        if (rec.ProposedChanges.Any(c => c.Optional))
        {
            actions.Add(($"Apply all {rec.ProposedChanges.Count} incl. optional (with backup)", () =>
            {
                CloseModal();
                var (ok, msg, _) = AutoTune.ApplyChanges(game, rec.ProposedChanges, includeOptional: true);
                if (ok) _values = KytyBridge.Load(game.TitleId, game.Path);
                _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
                Message(ok ? "AutoTune applied" : "AutoTune", msg);
            }));
        }
        ModalButtons(stack, actions.ToArray());
        Focus(_modalRows[0][0]);
    }

    private void ShowPresetPickerModal(Game game)
    {
        var current = KytyBridge.Load(game.TitleId, game.Path);
        HardwareSnapshot? hw = null;
        try { hw = HardwareCentre.Probe(); } catch { }

        var presets = new[]
        {
            AutoTune.BuildPreset("fidelity", game, current, hw),
            AutoTune.BuildPreset("balanced", game, current, hw),
            AutoTune.BuildPreset("performance", game, current, hw),
        };

        var stack = BeginModal($"BC-250 Presets — {game.Name}",
            "Choose a preset to preview exact setting changes. A profile backup is always saved first for instant rollback.");
        var entries = new StackPanel { Spacing = 10 };
        foreach (var p in presets)
        {
            var preset = p;
            var diffText = preset.Changes.Count == 0
                ? "Already matches current settings."
                : string.Join("  ·  ", preset.Changes.Select(c => $"{c.Key}: {c.CurrentValue}→{c.ProposedValue}"));
            var btn = Button($"{preset.Name}\n{preset.Description}\n{diffText}", () =>
            {
                CloseModal();
                if (preset.Changes.Count == 0)
                {
                    Message(preset.Name, "Your current profile already matches this preset.");
                    return;
                }
                Confirm($"Apply {preset.Name}?",
                    string.Join("\n", preset.Changes.Select(c => $"• {c.Label}: {c.CurrentValue} → {c.ProposedValue}\n   {c.Evidence}")),
                    "Apply with backup",
                    () =>
                    {
                        var (ok, msg, _) = AutoTune.ApplyChanges(game, preset.Changes, includeOptional: true);
                        if (ok) _values = KytyBridge.Load(game.TitleId, game.Path);
                        _saveStatus.Text = (ok ? "✓  " : "⚠  ") + msg;
                        Message(ok ? "Preset applied" : "Preset", msg);
                    });
            });
            btn.MinHeight = 82;
            entries.Children.Add(btn);
            _modalRows.Add([btn]);
        }
        stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 460 });
        ModalButtons(stack, ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void ShowLabRunPicker(Game game, List<LabRun> runs, bool isRunA)
    {
        if (runs.Count == 0)
        {
            Message("No Graphics Lab runs yet",
                $"Capture a session with opt-in telemetry or import a CSV trace for {game.Name} first.");
            return;
        }
        var stack = BeginModal(isRunA ? "Select Baseline Run A" : "Select Candidate Run B", game.Name);
        var entries = new StackPanel { Spacing = 8 };
        foreach (var r in runs.Take(20))
        {
            var run = r;
            var btn = Button($"{run.Label}   ·   {FormatLabRunSubtitle(run)}", () =>
            {
                if (isRunA) _labRunAPath = run.DirectoryPath;
                else _labRunBPath = run.DirectoryPath;
                CloseModal();
                if (_page == "settings") SetCategory(_category);
            });
            btn.MinHeight = 56;
            entries.Children.Add(btn);
            _modalRows.Add([btn]);
        }
        stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 440 });
        ModalButtons(stack, ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void ShowLabComparisonModal(LabComparison cmp, string viewMode)
    {
        var stack = BeginModal(
            "Graphics Lab — A/B Comparison",
            $"A (Baseline): {cmp.RunA.Label}    vs    B (Candidate): {cmp.RunB.Label}");
        var body = new StackPanel { Spacing = 14 };

        // Visual screenshot comparison (Side-by-Side / A Only / B Only)
        if (cmp.RunA.ScreenshotPath is not null || cmp.RunB.ScreenshotPath is not null)
        {
            var imgGrid = new Grid
            {
                ColumnDefinitions = viewMode == "split" ? new("*,*") : new("*"),
                ColumnSpacing = 16,
            };
            static Control MakeShotPane(string title, string? path, int decodeWidth)
            {
                var panel = new StackPanel { Spacing = 6 };
                panel.Children.Add(Text(title, 15, "#BBDFFF", FontWeight.SemiBold));
                if (path is not null && File.Exists(path))
                {
                    try
                    {
                        using var s = File.OpenRead(path);
                        var bmp = Bitmap.DecodeToWidth(s, decodeWidth);
                        panel.Children.Add(new Border
                        {
                            BorderBrush = Brush("#2E4A6D"),
                            BorderThickness = new(1),
                            CornerRadius = new(8),
                            ClipToBounds = true,
                            Child = new Image { Source = bmp, Stretch = Stretch.Uniform, MaxHeight = 320 },
                        });
                    }
                    catch (Exception e) when (e is IOException or ArgumentException or NotSupportedException)
                    {
                        panel.Children.Add(Note($"Could not decode screenshot: {e.Message}"));
                    }
                }
                else
                {
                    panel.Children.Add(Note("No screenshot attached to this run."));
                }
                return panel;
            }

            if (viewMode == "split")
            {
                var left = MakeShotPane($"Run A — {cmp.RunA.Label}", cmp.RunA.ScreenshotPath, 760);
                var right = MakeShotPane($"Run B — {cmp.RunB.Label}", cmp.RunB.ScreenshotPath, 760);
                imgGrid.Children.Add(left);
                Grid.SetColumn(right, 1);
                imgGrid.Children.Add(right);
            }
            else if (viewMode == "a")
            {
                imgGrid.Children.Add(MakeShotPane($"Run A — {cmp.RunA.Label}", cmp.RunA.ScreenshotPath, 1280));
            }
            else
            {
                imgGrid.Children.Add(MakeShotPane($"Run B — {cmp.RunB.Label}", cmp.RunB.ScreenshotPath, 1280));
            }
            body.Children.Add(imgGrid);
        }

        // Measured Frametime & Memory Deltas
        if (cmp.Metrics.Count > 0)
        {
            body.Children.Add(Text("Measured Telemetry & Frametime Deltas (Run A → Run B)", 19, "#BBDFFF", FontWeight.SemiBold));
            foreach (var m in cmp.Metrics)
            {
                var color = "#DCE8F6";
                if (m.Delta is { } d && Math.Abs(d) >= 0.05)
                {
                    var better = m.HigherIsBetter ? d > 0 : d < 0;
                    color = better ? "#9EF0B8" : "#FFBE9B";
                }
                body.Children.Add(Text($"• {m.Name}:   {GraphicsLab.FormatMetricDelta(m)}", 15, color));
            }
        }
        else
        {
            body.Children.Add(Note("Neither run has parsed CSV trace data attached."));
        }

        // Settings diff
        if (cmp.SettingsDiff.Count > 0)
        {
            body.Children.Add(Text("Profile Settings Changed (A → B)", 18, "#BBDFFF", FontWeight.SemiBold));
            foreach (var (k, va, vb) in cmp.SettingsDiff)
                body.Children.Add(Text($"• {k}:  {va}  →  {vb}", 14, "#C9D8EA"));
        }

        stack.Children.Add(new ScrollViewer { Content = body, MaxHeight = 520 });
        ModalButtons(stack,
            ("Close", CloseModal),
            ("Side-by-Side", () => ShowLabComparisonModal(cmp, "split")),
            ("View A", () => ShowLabComparisonModal(cmp, "a")),
            ("View B", () => ShowLabComparisonModal(cmp, "b")));
        Focus(_modalRows[0][0]);
    }
}
