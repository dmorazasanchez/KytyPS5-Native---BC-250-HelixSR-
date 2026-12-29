using System.Diagnostics;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Threading;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private UpdaterStatus? _updaterStatus;
    private UpdateCheckResult? _lastUpdateCheck;
    private bool _updaterLoading;
    private bool _updaterBusy;
    private string? _stagedKytyRelaunchTarget;
    private string? _stagedKytyVersion;
    private CancellationTokenSource? _updateCts;
    private Button? _updateBadge;

    private void CreateUpdateBadge(StackPanel brand)
    {
        var badge = Button("↻  Update available", () =>
        {
            if (_stagedKytyRelaunchTarget is { Length: > 0 } target && _stagedKytyVersion is { Length: > 0 } ver)
            {
                Confirm(
                    $"Restart to apply KytyPS5 {ver}?",
                    $"KytyPS5 {ver} has been verified and installed.\nRestart now to switch to the updated version.",
                    "Restart now",
                    () => RelaunchIntoUpdatedAppImage(target));
                return;
            }
            ShowSettings(null, "Updates");
        }, "nav");
        badge.FontSize = 15;
        badge.MinHeight = 34;
        badge.Padding = new(14, 4);
        badge.Background = Brush("#1D436B");
        badge.BorderBrush = Brush("#7FB6FF");
        badge.BorderThickness = new(1);
        badge.CornerRadius = new(17);
        badge.IsVisible = false;
        _updateBadge = badge;
        brand.Children.Add(badge);
    }

    private void RefreshUpdateBadge()
    {
        if (_updateBadge is null) return;
        if (!string.IsNullOrEmpty(_stagedKytyRelaunchTarget) && !string.IsNullOrEmpty(_stagedKytyVersion))
        {
            _updateBadge.Content = $"↻  Restart for v{_stagedKytyVersion}";
            _updateBadge.Background = Brush("#1A4A35");
            _updateBadge.BorderBrush = Brush("#8AF0B8");
            _updateBadge.IsVisible = true;
            return;
        }
        var kytyAvail = _lastUpdateCheck?.Kyty?.UpdateAvailable == true &&
                        !string.Equals(_updaterStatus?.Kyty.Version, _lastUpdateCheck.Kyty.LatestVersion, StringComparison.Ordinal);
        var helixAvail = _lastUpdateCheck?.Helix?.UpdateAvailable == true &&
                         !string.Equals(_updaterStatus?.Helix.InstalledVersion, _lastUpdateCheck.Helix.LatestVersion, StringComparison.Ordinal);
        if (kytyAvail && helixAvail)
        {
            _updateBadge.Content = "↻  KytyPS5 & HelixSR updates";
            _updateBadge.Background = Brush("#1D436B");
            _updateBadge.BorderBrush = Brush("#7FB6FF");
            _updateBadge.IsVisible = true;
        }
        else if (kytyAvail)
        {
            _updateBadge.Content = $"↻  KytyPS5 v{_lastUpdateCheck!.Kyty!.LatestVersion} available";
            _updateBadge.Background = Brush("#1D436B");
            _updateBadge.BorderBrush = Brush("#7FB6FF");
            _updateBadge.IsVisible = true;
        }
        else if (helixAvail)
        {
            _updateBadge.Content = $"↻  HelixSR v{_lastUpdateCheck!.Helix!.LatestVersion} available";
            _updateBadge.Background = Brush("#1D436B");
            _updateBadge.BorderBrush = Brush("#7FB6FF");
            _updateBadge.IsVisible = true;
        }
        else
        {
            _updateBadge.IsVisible = false;
        }
    }

    private async Task StartBackgroundUpdateCheckAsync()
    {
        if (_closing || _updaterBusy) return;
        if (!_preferences.Updates.CheckOnStartup) return;
        if (UpdateService.ResolveScriptPath() is null) return;

        try
        {
            var status = await UpdateService.GetStatusAsync();
            if (_closing) return;
            _updaterStatus = status;
            if (status.LastCheck is not null) _lastUpdateCheck = status.LastCheck;

            var check = await UpdateService.CheckUpdatesAsync(_preferences.Updates.IncludePrereleases);
            if (_closing) return;
            _lastUpdateCheck = check;
            _updaterStatus = await UpdateService.GetStatusAsync();
            if (_closing) return;

            // Optional silent auto-update for MIT HLX FSR 4 when enabled by the user
            if (_preferences.Updates.AutoUpdateHelixFsr4 &&
                check.Helix is { UpdateAvailable: true, Error: null } &&
                !_updaterBusy && _gameProcess is null && !_launching)
            {
                _updaterBusy = true;
                try
                {
                    var helixRes = await UpdateService.UpdateHelixAsync(
                        zipPath: null,
                        includePrereleases: _preferences.Updates.IncludePrereleases,
                        buildDlss: false,
                        vulkan: _preferences.Updates.HelixDlssVulkan,
                        noCache: false,
                        dlssDllPath: null,
                        consentNvidia: false);
                    if (helixRes.Ok && !_closing)
                    {
                        _updaterStatus = await UpdateService.GetStatusAsync();
                        _lastUpdateCheck = await UpdateService.CheckUpdatesAsync(_preferences.Updates.IncludePrereleases);
                    }
                }
                finally { _updaterBusy = false; }
            }

            // Optional background auto-apply for KytyPS5 AppImage (downloads, SHA-256 verifies, installs atomically;
            // user chooses when to restart via the header pill or Updates page so gameplay is never interrupted).
            if (_preferences.Updates.AutoApplyKytyUpdates &&
                _updaterStatus?.Kyty is { Writable: true, Mode: "appimage" or "appimage_symlink" } &&
                check.Kyty is { UpdateAvailable: true, Error: null } &&
                !_updaterBusy && _gameProcess is null && !_launching)
            {
                _updaterBusy = true;
                try
                {
                    var kytyRes = await UpdateService.UpdateKytyAsync(
                        includePrereleases: _preferences.Updates.IncludePrereleases,
                        destDir: null,
                        force: false);
                    if (kytyRes.Ok && kytyRes.Data is { } data &&
                        data.TryGetProperty("updated", out var u) && u.ValueKind == System.Text.Json.JsonValueKind.True)
                    {
                        _stagedKytyRelaunchTarget = data.TryGetProperty("relaunch_target", out var rt) ? rt.GetString() : null;
                        _stagedKytyVersion = data.TryGetProperty("version", out var v) ? v.GetString() : check.Kyty.LatestVersion;
                        if (!_closing) _updaterStatus = await UpdateService.GetStatusAsync();
                    }
                }
                finally { _updaterBusy = false; }
            }

            if (!_closing)
            {
                RefreshUpdateBadge();
                if (_page == "settings" && _groups[_category].Id == "Updates" && _modal is null)
                    RefreshUpdatesPage();
            }
        }
        catch (Exception ex) when (ex is IOException or OperationCanceledException or System.ComponentModel.Win32Exception)
        {
            Console.Error.WriteLine("[Updater] Startup check skipped: " + ex.Message);
        }
    }

    private void RefreshUpdatesPage(string? focusName = null)
    {
        if (_page != "settings" || _groups[_category].Id != "Updates") return;
        SetCategory(_category);
        var target = focusName is not null ? _rows.FirstOrDefault(r => r.Name == focusName) : null;
        Focus(target ?? _rows.FirstOrDefault());
    }

    private async void EnsureUpdaterStatusLoadedAsync()
    {
        if (_updaterLoading || _closing) return;
        _updaterLoading = true;
        try
        {
            var status = await UpdateService.GetStatusAsync();
            if (_closing) return;
            _updaterStatus = status;
            if (_lastUpdateCheck is null && status.LastCheck is not null)
                _lastUpdateCheck = status.LastCheck;
            RefreshUpdateBadge();
            if (_page == "settings" && _groups[_category].Id == "Updates" && _modal is null)
            {
                var focusedName = (FocusManager?.GetFocusedElement() as Button)?.Name;
                RefreshUpdatesPage(focusedName);
            }
        }
        catch (Exception ex) when (ex is IOException or System.ComponentModel.Win32Exception)
        {
            Console.Error.WriteLine("[Updater] Status probe failed: " + ex.Message);
        }
        finally
        {
            _updaterLoading = false;
        }
    }

    private void AddUpdatesSettings(StackPanel content)
    {
        if (_updaterStatus is null && !_updaterLoading &&
            Environment.GetEnvironmentVariable("KYTYPS5_UI_SMOKE_DIR") is null &&
            Environment.GetEnvironmentVariable("KYTYPS5_POINTER_TEST_DIR") is null)
            EnsureUpdaterStatusLoadedAsync();

        var st = _updaterStatus;
        var chk = _lastUpdateCheck ?? st?.LastCheck;

        // ---- Overview status card ----
        content.Children.Add(BuildUpdatesStatusCard(st, chk));

        // ---- Section: KytyPS5 Updates ----
        AddUpdatesSectionHeading(content, "KYTYPS5 NATIVE BC-250");

        var checkValue = _updaterBusy ? "Working…" : (chk is null ? "Check now" : "Re-check");
        var checkDesc = chk is null
            ? "Queries GitHub releases for both KytyPS5 Native BC-250 and official HelixSR."
            : $"Last checked: {chk.CheckedAt}  ·  Channel: {(chk.IncludePrereleases ? "Pre-releases included" : "Stable")}";
        var checkRow = Setting("Check for updates now", checkValue, checkDesc);
        checkRow.Name = "UpdatesCheckNow";
        checkRow.Click += (_, _) => RunCheckUpdatesInteractive();
        content.Children.Add(checkRow);

        if (!string.IsNullOrEmpty(_stagedKytyRelaunchTarget) && !string.IsNullOrEmpty(_stagedKytyVersion))
        {
            var restartRow = Setting(
                $"Restart KytyPS5 to apply v{_stagedKytyVersion}",
                "Restart now",
                $"Verified update is installed at {_stagedKytyRelaunchTarget}. Saves and settings are preserved.");
            restartRow.Name = "UpdatesRestartNow";
            restartRow.Click += (_, _) => RelaunchIntoUpdatedAppImage(_stagedKytyRelaunchTarget!);
            content.Children.Add(restartRow);
        }

        var kytyAvail = chk?.Kyty?.UpdateAvailable == true &&
                        !string.Equals(st?.Kyty.Version, chk.Kyty.LatestVersion, StringComparison.Ordinal);
        var helixFsrAvail = chk?.Helix?.UpdateAvailable == true &&
                            !string.Equals(st?.Helix.InstalledVersion, chk.Helix.LatestVersion, StringComparison.Ordinal);
        if (kytyAvail && helixFsrAvail)
        {
            var allRow = Setting(
                "Update all available (HelixSR FSR 4 + KytyPS5)",
                "Update all",
                $"Installs official HelixSR v{chk!.Helix!.LatestVersion} (HLX FSR 4) and KytyPS5 v{chk.Kyty!.LatestVersion} with SHA-256 verification.");
            allRow.Name = "UpdatesAll";
            allRow.Click += (_, _) => RunUpdateAllInteractive();
            content.Children.Add(allRow);
        }

        var kytyMode = st?.Kyty.Mode ?? "directory";
        var kytyActionTitle = kytyMode is "appimage" or "appimage_symlink"
            ? (kytyAvail ? $"Update KytyPS5 to v{chk!.Kyty!.LatestVersion}" : "Update / Reinstall KytyPS5 AppImage")
            : (kytyAvail ? $"Download KytyPS5 v{chk!.Kyty!.LatestVersion} AppImage" : "Download latest KytyPS5 AppImage");
        var kytyActionValue = kytyAvail
            ? $"v{chk!.Kyty!.LatestVersion}"
            : (st is null ? "Checking…" : $"v{st.Kyty.Version} (current)");
        var kytyActionDesc = kytyMode is "appimage" or "appimage_symlink"
            ? "Downloads the official x86_64 AppImage from GitHub, verifies SHA-256, keeps a rollback backup, and swaps atomically."
            : "Running from an unpacked project directory. Downloads and SHA-256 verifies the official AppImage into ~/Applications.";
        var kytyUpdateRow = Setting(kytyActionTitle, kytyActionValue, kytyActionDesc);
        kytyUpdateRow.Name = "UpdatesKytyApply";
        kytyUpdateRow.Click += (_, _) => PromptKytyUpdate(force: !kytyAvail);
        content.Children.Add(kytyUpdateRow);

        if (!string.IsNullOrWhiteSpace(chk?.Kyty?.Notes))
        {
            var notesRow = Setting("View KytyPS5 release notes", chk.Kyty.Tag ?? "View",
                $"Published {chk.Kyty.PublishedAt}  ·  {chk.Kyty.AssetName} ({UpdateService.FormatSize(chk.Kyty.AssetSize)})");
            notesRow.Name = "UpdatesKytyNotes";
            notesRow.Click += (_, _) => ShowReleaseNotesModal($"KytyPS5 {chk.Kyty.Tag}", chk.Kyty.Notes);
            content.Children.Add(notesRow);
        }

        if (st?.Kyty.RollbackAvailable == true)
        {
            var prevVer = st.Kyty.RollbackVersion ?? "previous";
            var rbRow = Setting("Roll back KytyPS5 AppImage", $"Restore {prevVer}",
                "Atomically restores the backed-up previous AppImage without touching saves or settings.");
            rbRow.Name = "UpdatesKytyRollback";
            rbRow.Click += (_, _) => Confirm(
                $"Roll back KytyPS5 to {prevVer}?",
                "Your previous AppImage backup will be restored and KytyPS5 will offer to restart.",
                "Roll back",
                () => RunKytyRollbackInteractive());
            content.Children.Add(rbRow);
        }

        // ---- Section: HelixSR & HLX DLSS (Model E) ----
        AddUpdatesSectionHeading(content, "HELIXSR & HLX DLSS (MODEL E)");

        var helixInstVer = st?.Helix.InstalledVersion;
        var helixLatest = chk?.Helix?.LatestVersion;
        var fsrTitle = st?.Helix.Fsr4Installed == true
            ? (helixFsrAvail && helixLatest is not null ? $"Update HelixSR (HLX FSR 4) to v{helixLatest}" : "Update / Reinstall HelixSR (HLX FSR 4)")
            : "Install HelixSR (HLX FSR 4)";
        var fsrValue = st is null
            ? "Checking…"
            : st.Helix.Fsr4Installed
                ? (helixFsrAvail && helixLatest is not null ? $"v{helixInstVer} → v{helixLatest}" : $"v{helixInstVer} installed")
                : "Not installed";
        var fsrRow = Setting(fsrTitle, fsrValue,
            "Downloads the unmodified official HelixSR ZIP from GitHub (SHA-256 verified) and installs prebuilt HLX FSR 4 (DX12 + Vulkan) and notices.");
        fsrRow.Name = "UpdatesHelixFsr4";
        fsrRow.Click += (_, _) => PromptHelixFsr4Update();
        content.Children.Add(fsrRow);

        var dlssValue = st is null
            ? "Checking…"
            : st.Helix.DlssInstalled
                ? (st.Helix.DlssVulkan
                    ? $"Ready · Vulkan + DX12 ({st.Helix.DlssShaders})"
                    : $"DX12 only ({st.Helix.DlssShaders}) · rebuild for Vulkan")
                : "Not built";
        var dlssDesc = st?.Helix.BuildCachePresent == true
            ? "Builds HLX DLSS Model E locally using unmodified official HelixSR setup (cached weights/shaders detected for fast rebuilds). Requires NVIDIA DLSS 310.7.0 consent or local DLL."
            : "Synthesizes HLX DLSS Model E locally on this PC using unmodified official HelixSR setup. Requires Proton 11 and NVIDIA DLSS 310.7.0 consent or local DLL.";
        var dlssRow = Setting("Build / Update HLX DLSS (Model E)", dlssValue, dlssDesc);
        dlssRow.Name = "UpdatesHelixDlssBuild";
        dlssRow.Click += (_, _) => ShowHelixDlssBuildModal();
        content.Children.Add(dlssRow);

        var protonVal = st is null
            ? "Checking…"
            : st.Proton.Registered
                ? (st.Proton.Version ?? "Proton 11 ready")
                : (st.Proton.Candidates.Any(c => c.Compatible)
                    ? $"Select ({st.Proton.Candidates.Count(c => c.Compatible)} found)"
                    : "Not registered");
        var protonDesc = st?.Proton.Path is { Length: > 0 } pp
            ? $"Active Proton 11: {pp}"
            : "Required for running HelixSR's HLX IPC helper and compiling HLX DLSS shaders locally.";
        var protonRow = Setting("Proton Wine 11 for HelixSR", protonVal, protonDesc);
        protonRow.Name = "UpdatesProtonSelect";
        protonRow.Click += (_, _) => ShowProtonPickerModal();
        content.Children.Add(protonRow);

        var importDesc = st?.Tools.LocalReleases.Count > 0
            ? $"{st.Tools.LocalReleases.Count} local HelixSR-Desktop release(s) detected, or browse for any official HelixSR-*.zip / folder."
            : "Import an official HelixSR-*.zip or already-built HelixSR release directory from disk (works offline).";
        var importRow = Setting("Import local HelixSR ZIP or folder", "Import…", importDesc);
        importRow.Name = "UpdatesHelixImport";
        importRow.Click += (_, _) => ShowLocalHelixImportModal();
        content.Children.Add(importRow);

        if (!string.IsNullOrWhiteSpace(chk?.Helix?.Notes))
        {
            var hNotesRow = Setting("View HelixSR release notes", chk.Helix.Tag ?? "View",
                $"Published {chk.Helix.PublishedAt}  ·  {chk.Helix.AssetName} ({UpdateService.FormatSize(chk.Helix.AssetSize)})");
            hNotesRow.Name = "UpdatesHelixNotes";
            hNotesRow.Click += (_, _) => ShowReleaseNotesModal($"HelixSR {chk.Helix.Tag}", chk.Helix.Notes);
            content.Children.Add(hNotesRow);
        }

        if (st?.Helix.DlssRollbackAvailable == true)
        {
            var hRbRow = Setting("Roll back HLX DLSS DLL", "Restore backup",
                "Restores the previous local helixsr.dll backup in your upscalers folder.");
            hRbRow.Name = "UpdatesHelixDlssRollback";
            hRbRow.Click += (_, _) => Confirm(
                "Restore previous HLX DLSS DLL?",
                "Swaps your current helixsr.dll back to the previous local backup.",
                "Restore",
                () => RunHelixDlssRollbackInteractive());
            content.Children.Add(hRbRow);
        }

        // ---- Section: QSSR (Native ML — User-Supplied PRX) ----
        AddUpdatesSectionHeading(content, "QSSR (NATIVE ML — USER-SUPPLIED PRX)");

        var qssrInstalled = st?.Qssr.Installed == true;
        var qssrValue = st is null
            ? "Checking…"
            : qssrInstalled
                ? (st.Qssr.DefaultWeightSet is { Length: > 0 } ws
                    ? $"Ready ({UpdateService.FormatSize(st.Qssr.Size)} · {ws})"
                    : $"Ready ({UpdateService.FormatSize(st.Qssr.Size)})")
                : "Not installed · Add PRX…";
        var qssrDesc = qssrInstalled
            ? $"Installed at {st!.Qssr.Path}. Runs Sony QSSR natively on BC-250 compute (~164 MiB at 4K, zero staging copies). Select QSSR (Native ML) in Upscaling."
            : "QSSR (libScePsmlMfsr2b.prx) is not bundled for licensing reasons. Add your own libScePsmlMfsr2b.prx file, or extract it from your Control Resonant .zar/.lz4.zar archive or folder.";
        var qssrRow = Setting(qssrInstalled ? "Manage / Replace QSSR PRX" : "Add QSSR PRX (libScePsmlMfsr2b.prx)", qssrValue, qssrDesc);
        qssrRow.Name = "UpdatesQssrImport";
        qssrRow.Click += (_, _) => ShowQssrImportModal();
        content.Children.Add(qssrRow);

        // ---- Section: Auto-Update Preferences ----
        AddUpdatesSectionHeading(content, "AUTO-UPDATE PREFERENCES");

        void TogglePref(string name, string title, Func<bool> read, Action<bool> write, string description, string onLabel = "On", string offLabel = "Off")
        {
            var row = Setting(title, read() ? onLabel : offLabel, description);
            row.Name = name;
            void Flip(int _)
            {
                using var op = _audio.Sounds.Operation();
                var next = !read();
                write(next);
                _preferences.Save();
                UpdateRowValue(row, next ? onLabel : offLabel);
                _audio.Sounds.Request(next ? UiSound.Enable : UiSound.Disable);
                _saveStatus.Text = "✓  Update preferences saved.";
            }
            row.Click += (_, _) => Flip(1);
            _adjust[row] = Flip;
            content.Children.Add(row);
        }

        TogglePref("PrefCheckStartup", "Check for updates on startup",
            () => _preferences.Updates.CheckOnStartup,
            v => _preferences.Updates.CheckOnStartup = v,
            "Checks GitHub quietly in the background when KytyPS5 opens and shows a header badge if updates exist.");

        TogglePref("PrefAutoKyty", "Auto-update KytyPS5 AppImage",
            () => _preferences.Updates.AutoApplyKytyUpdates,
            v => _preferences.Updates.AutoApplyKytyUpdates = v,
            "When running as a writable AppImage, automatically downloads, SHA-256 verifies, and stages new KytyPS5 releases on startup (prompts before restarting).");

        TogglePref("PrefAutoHelix", "Auto-update HelixSR (HLX FSR 4)",
            () => _preferences.Updates.AutoUpdateHelixFsr4,
            v => _preferences.Updates.AutoUpdateHelixFsr4 = v,
            "Automatically downloads official verified HelixSR updates and refreshes MIT HLX FSR 4. HLX DLSS rebuilds still ask for NVIDIA download consent.");

        TogglePref("PrefPrerelease", "Include pre-release / beta builds",
            () => _preferences.Updates.IncludePrereleases,
            v => _preferences.Updates.IncludePrereleases = v,
            "Allows checking and installing release candidates and pre-releases in addition to stable releases.");

        TogglePref("PrefHelixVulkan", "Build HLX DLSS with native Vulkan shaders",
            () => _preferences.Updates.HelixDlssVulkan,
            v => _preferences.Updates.HelixDlssVulkan = v,
            "Passes --vulkan to official helixsr_setup.py so KytyPS5's Vulkan-first helper runs HLX DLSS Model E natively in Vulkan instead of D3D12.",
            "On (Recommended)", "Off (DX12 only)");
    }

    private static void AddUpdatesSectionHeading(StackPanel content, string title) =>
        content.Children.Add(new TextBlock
        {
            Text = title,
            FontSize = 14,
            FontWeight = FontWeight.SemiBold,
            Foreground = Brush("#7FB6FF"),
            Margin = new(4, 14, 0, 2),
        });

    private static Border BuildUpdatesStatusCard(UpdaterStatus? st, UpdateCheckResult? chk)
    {
        var box = new StackPanel { Spacing = 8 };
        if (st is null)
        {
            box.Children.Add(Text("Inspecting local KytyPS5, HelixSR, and Proton status…", 17, "#BED9F4"));
        }
        else
        {
            var kytyState = chk?.Kyty?.Error is { Length: > 0 } kerr
                ? $"Check error: {kerr}"
                : chk?.Kyty?.UpdateAvailable == true
                    ? $"Update available: v{chk.Kyty.LatestVersion} ({UpdateService.FormatSize(chk.Kyty.AssetSize)})"
                    : chk?.Kyty?.LatestVersion is { Length: > 0 } lv
                        ? $"Up to date (latest v{lv})"
                        : "Not checked online yet";
            var modeTag = st.Kyty.Mode switch
            {
                "appimage" => "AppImage (self-update ready)",
                "appimage_symlink" => "AppImage symlink (self-update ready)",
                _ => "Unpacked project tree",
            };
            box.Children.Add(Text($"KytyPS5 Native BC-250  v{st.Kyty.Version}   ·   {modeTag}", 19, "#F5F6FA", FontWeight.SemiBold));
            box.Children.Add(Text(kytyState, 16, chk?.Kyty?.UpdateAvailable == true ? "#8AF0B8" : "#A7B9CE"));

            var fsrSummary = st.Helix.Fsr4Installed
                ? $"HLX FSR 4: Installed (v{st.Helix.InstalledVersion ?? "unknown"})"
                : "HLX FSR 4: Not installed";
            var dlssSummary = st.Helix.DlssInstalled
                ? $"HLX DLSS Model E: Ready ({UpdateService.FormatSize(st.Helix.DlssSize)} · {(st.Helix.DlssVulkan ? "Vulkan + DX12" : "DX12 only")} · {st.Helix.DlssShaders} shaders)"
                : "HLX DLSS Model E: Not built";
            var helixUpdateNote = chk?.Helix?.UpdateAvailable == true && chk.Helix.LatestVersion is not null
                ? $"   ·   HelixSR v{chk.Helix.LatestVersion} available"
                : chk?.Helix?.LatestVersion is { Length: > 0 } hlv
                    ? $"   ·   Latest v{hlv}"
                    : "";
            box.Children.Add(Text(fsrSummary + helixUpdateNote, 16, st.Helix.Fsr4Installed ? "#C9E6FF" : "#FFD27D"));
            box.Children.Add(Text(dlssSummary, 16, st.Helix.DlssInstalled && st.Helix.DlssVulkan ? "#8AF0B8" : "#FFD27D"));

            var qssrSummary = st.Qssr.Installed
                ? $"QSSR (Native ML): Ready ({UpdateService.FormatSize(st.Qssr.Size)}{(st.Qssr.DefaultWeightSet is { Length: > 0 } qws ? $" · {qws}" : "")})"
                : "QSSR (Native ML): Not installed (add your own libScePsmlMfsr2b.prx below)";
            box.Children.Add(Text(qssrSummary, 16, st.Qssr.Installed ? "#8AF0B8" : "#FFD27D"));

            var protonLine = st.Proton.Registered
                ? $"Proton 11: {st.Proton.Version}   ·   DXC: {(st.Tools.DxcWin is not null ? "cached" : "auto-download")}   ·   Build cache: {(st.Helix.BuildCachePresent ? "present" : "empty")}"
                : $"Proton 11: Not registered ({st.Proton.Candidates.Count(c => c.Compatible)} compatible install(s) detected)";
            box.Children.Add(Text(protonLine, 14, "#9BB0C9"));
        }

        return new Border
        {
            Background = Brush("#132336"),
            BorderBrush = Brush("#294566"),
            BorderThickness = new(1),
            CornerRadius = new(10),
            Padding = new(20, 16),
            Margin = new(0, 0, 0, 8),
            Child = box,
        };
    }

    private (TextBlock Stage, TextBlock Detail, ProgressBar Bar, TextBox Log, Action<UpdateProgressEvent> Apply, Action FinishButtons)
        BeginProgressModal(string title, string initialMessage, CancellationTokenSource cts)
    {
        var stack = BeginModal(title, initialMessage);
        stack.Spacing = 14;
        var stageText = Text("Starting…", 20, "#BBDFFF", FontWeight.SemiBold);
        var detailText = Text(initialMessage, 17, "#C8D7E8");
        var bar = new ProgressBar
        {
            Minimum = 0,
            Maximum = 100,
            Value = 0,
            IsIndeterminate = true,
            Height = 16,
            Foreground = Brush("#6DB3FF"),
            Background = Brush("#1C2C40"),
            CornerRadius = new(8),
        };
        var logLines = new List<string>();
        var logBox = new TextBox
        {
            Text = "",
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            FontFamily = FontFamily.Parse("monospace"),
            FontSize = 14,
            Height = 310,
        };
        stack.Children.Add(stageText);
        stack.Children.Add(bar);
        stack.Children.Add(detailText);
        stack.Children.Add(logBox);

        ModalButtons(stack, ("Cancel", () =>
        {
            if (!cts.IsCancellationRequested)
            {
                stageText.Text = "Cancelling…";
                cts.Cancel();
            }
            else CloseModal();
        }));
        _modalBack = () =>
        {
            if (!cts.IsCancellationRequested) cts.Cancel();
            else CloseModal();
        };
        Focus(_modalRows[0][0]);

        void Apply(UpdateProgressEvent ev)
        {
            Dispatcher.UIThread.Post(() =>
            {
                if (_closing) return;
                if (ev.Event == "stage" && !string.IsNullOrEmpty(ev.Message))
                {
                    stageText.Text = ev.Stage.ToUpperInvariant();
                    detailText.Text = ev.Message;
                    logLines.Add($"[{ev.Stage}] {ev.Message}");
                }
                else if (ev.Event == "progress")
                {
                    if (!string.IsNullOrEmpty(ev.Stage)) stageText.Text = ev.Stage.ToUpperInvariant();
                    if (ev.Percent is { } pct)
                    {
                        bar.IsIndeterminate = false;
                        bar.Value = Math.Clamp(pct, 0, 100);
                    }
                    if (!string.IsNullOrEmpty(ev.Message)) detailText.Text = ev.Message;
                }
                else if (ev.Event == "log" && !string.IsNullOrEmpty(ev.Line))
                {
                    logLines.Add(ev.Line);
                }
                if (logLines.Count > 250) logLines.RemoveRange(0, logLines.Count - 250);
                logBox.Text = string.Join('\n', logLines);
                logBox.CaretIndex = logBox.Text.Length;
            });
        }

        void FinishButtons()
        {
            if (_modalRows.Count > 0 && _modalRows[0].Count > 0)
            {
                _modalRows[0][0].Content = "Close";
                _modalBack = CloseModal;
            }
        }

        return (stageText, detailText, bar, logBox, Apply, FinishButtons);
    }

    private async void RunCheckUpdatesInteractive()
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        _updateCts?.Dispose();
        _updateCts = new CancellationTokenSource();
        var cts = _updateCts;
        var modal = BeginProgressModal("Checking for updates", "Contacting GitHub releases for KytyPS5 and HelixSR…", cts);
        try
        {
            var progress = new Progress<UpdateProgressEvent>(modal.Apply);
            var check = await UpdateService.CheckUpdatesAsync(_preferences.Updates.IncludePrereleases, progress, cts.Token);
            var status = await UpdateService.GetStatusAsync(cts.Token);
            if (_closing) return;
            _lastUpdateCheck = check;
            _updaterStatus = status;
            RefreshUpdateBadge();
            CloseModal();
            RefreshUpdatesPage("UpdatesCheckNow");

            var lines = new List<string>();
            if (check.Kyty is { } k)
                lines.Add(k.Error is not null
                    ? $"KytyPS5: {k.Error}"
                    : k.UpdateAvailable
                        ? $"KytyPS5: Update available — v{k.CurrentVersion} → v{k.LatestVersion}"
                        : $"KytyPS5: Up to date (v{k.CurrentVersion})");
            if (check.Helix is { } h)
                lines.Add(h.Error is not null
                    ? $"HelixSR: {h.Error}"
                    : h.UpdateAvailable
                        ? $"HelixSR: Update available — v{h.InstalledVersion ?? "none"} → v{h.LatestVersion}"
                        : $"HelixSR: Up to date (v{h.InstalledVersion ?? h.LatestVersion})");
            _saveStatus.Text = "✓  " + string.Join("   ·   ", lines);
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        catch (Exception ex)
        {
            if (!_closing) { CloseModal(); Message("Update check failed", ex.Message); }
        }
        finally
        {
            _updaterBusy = false;
        }
    }

    private void PromptKytyUpdate(bool force)
    {
        if (_updaterBusy) return;
        var st = _updaterStatus;
        var k = _lastUpdateCheck?.Kyty;
        var isAppImage = st?.Kyty.Mode is "appimage" or "appimage_symlink";
        var summary = k?.LatestVersion is not null
            ? $"Current: v{k.CurrentVersion}   →   Target: v{k.LatestVersion} ({UpdateService.FormatSize(k.AssetSize)})\n" +
              (isAppImage
                  ? $"Will verify SHA-256, back up your current AppImage, and update {st!.Kyty.AppImagePath} atomically.\nYour saves, patches, and settings will not be modified."
                  : "Running from an unpacked directory. The verified AppImage will be downloaded to ~/Applications.")
            : "Will check GitHub for the latest KytyPS5 Native BC-250 release, verify SHA-256, and download it.";
        Confirm(
            isAppImage ? "Install KytyPS5 update?" : "Download KytyPS5 AppImage?",
            summary,
            isAppImage ? "Download & install" : "Download & verify",
            () => RunKytyUpdateInteractive(force));
    }

    private async void RunKytyUpdateInteractive(bool force)
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        _updateCts?.Dispose();
        _updateCts = new CancellationTokenSource();
        var cts = _updateCts;
        var modal = BeginProgressModal("Updating KytyPS5 Native BC-250", "Downloading and verifying official release…", cts);
        try
        {
            var progress = new Progress<UpdateProgressEvent>(modal.Apply);
            var res = await UpdateService.UpdateKytyAsync(_preferences.Updates.IncludePrereleases, null, force, progress, cts.Token);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            CloseModal();
            if (!res.Ok)
            {
                Message("KytyPS5 update failed", res.Error ?? "Unknown error.");
                RefreshUpdatesPage("UpdatesKytyApply");
                return;
            }
            if (res.Data is { } data && data.TryGetProperty("already_current", out var ac) && ac.ValueKind == System.Text.Json.JsonValueKind.True)
            {
                _saveStatus.Text = "✓  KytyPS5 is already up to date.";
                RefreshUpdatesPage("UpdatesKytyApply");
                return;
            }
            var ver = res.Data is { } d1 && d1.TryGetProperty("version", out var v) ? v.GetString() ?? "latest" : "latest";
            var mode = res.Data is { } d2 && d2.TryGetProperty("mode", out var m) ? m.GetString() ?? "" : "";
            var target = res.Data is { } d3 && d3.TryGetProperty("relaunch_target", out var rt) ? rt.GetString() : null;
            var installed = res.Data is { } d4 && d4.TryGetProperty("installed_path", out var ip) ? ip.GetString() : target;

            if (mode is "appimage" or "appimage_symlink" && !string.IsNullOrEmpty(target))
            {
                _stagedKytyRelaunchTarget = target;
                _stagedKytyVersion = ver;
                RefreshUpdateBadge();
                RefreshUpdatesPage("UpdatesRestartNow");
                Confirm(
                    $"KytyPS5 v{ver} installed",
                    $"Verified and installed to:\n{installed}\n\nRestart KytyPS5 now to run v{ver}?",
                    "Restart now",
                    () => RelaunchIntoUpdatedAppImage(target));
            }
            else
            {
                RefreshUpdatesPage("UpdatesKytyApply");
                Message($"KytyPS5 v{ver} downloaded",
                    $"Verified official AppImage saved to:\n{installed}\n\nYou can launch it directly or keep developing in this tree.");
            }
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        catch (Exception ex)
        {
            if (!_closing) { CloseModal(); Message("KytyPS5 update failed", ex.Message); }
        }
        finally
        {
            _updaterBusy = false;
        }
    }

    private async void RunUpdateAllInteractive()
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        _updateCts?.Dispose();
        _updateCts = new CancellationTokenSource();
        var cts = _updateCts;
        var modal = BeginProgressModal("Updating HelixSR & KytyPS5", "Updating official HelixSR (HLX FSR 4) first, then KytyPS5…", cts);
        try
        {
            var progress = new Progress<UpdateProgressEvent>(modal.Apply);
            var hRes = await UpdateService.UpdateHelixAsync(
                zipPath: null,
                includePrereleases: _preferences.Updates.IncludePrereleases,
                buildDlss: false,
                vulkan: _preferences.Updates.HelixDlssVulkan,
                noCache: false,
                dlssDllPath: null,
                consentNvidia: false,
                progress: progress,
                ct: cts.Token);
            if (!hRes.Ok)
            {
                if (!_closing) { CloseModal(); Message("HelixSR update failed", hRes.Error ?? "Unknown error."); }
                return;
            }
            var kRes = await UpdateService.UpdateKytyAsync(
                _preferences.Updates.IncludePrereleases, null, false, progress, cts.Token);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            CloseModal();
            if (!kRes.Ok)
            {
                Message("KytyPS5 update failed (HelixSR succeeded)", kRes.Error ?? "Unknown error.");
                RefreshUpdatesPage();
                return;
            }
            var ver = kRes.Data is { } d1 && d1.TryGetProperty("version", out var v) ? v.GetString() ?? "latest" : "latest";
            var mode = kRes.Data is { } d2 && d2.TryGetProperty("mode", out var m) ? m.GetString() ?? "" : "";
            var target = kRes.Data is { } d3 && d3.TryGetProperty("relaunch_target", out var rt) ? rt.GetString() : null;
            if (mode is "appimage" or "appimage_symlink" && !string.IsNullOrEmpty(target))
            {
                _stagedKytyRelaunchTarget = target;
                _stagedKytyVersion = ver;
                RefreshUpdateBadge();
                RefreshUpdatesPage();
                Confirm(
                    $"HelixSR & KytyPS5 v{ver} updated",
                    $"Official HelixSR (HLX FSR 4) and KytyPS5 v{ver} have been verified and installed.\nRestart now to launch v{ver}?",
                    "Restart now",
                    () => RelaunchIntoUpdatedAppImage(target));
            }
            else
            {
                RefreshUpdatesPage();
                Message("Updates completed", $"HelixSR (HLX FSR 4) updated and KytyPS5 v{ver} AppImage downloaded to:\n{target}");
            }
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        catch (Exception ex)
        {
            if (!_closing) { CloseModal(); Message("Update failed", ex.Message); }
        }
        finally
        {
            _updaterBusy = false;
        }
    }

    private async void RunKytyRollbackInteractive()
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        try
        {
            var res = await UpdateService.RollbackKytyAsync();
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            if (!res.Ok) { Message("Rollback failed", res.Error ?? "Unknown error."); return; }
            var ver = res.Data is { } d1 && d1.TryGetProperty("version", out var v) ? v.GetString() ?? "previous" : "previous";
            var target = res.Data is { } d2 && d2.TryGetProperty("relaunch_target", out var rt) ? rt.GetString() : null;
            if (!string.IsNullOrEmpty(target))
            {
                _stagedKytyRelaunchTarget = target;
                _stagedKytyVersion = ver;
                RefreshUpdateBadge();
                RefreshUpdatesPage();
                Confirm($"Rolled back to {ver}", "Restart KytyPS5 now to run the restored version?", "Restart now",
                    () => RelaunchIntoUpdatedAppImage(target));
            }
        }
        finally { _updaterBusy = false; }
    }

    private void RelaunchIntoUpdatedAppImage(string targetAppImage)
    {
        if (_gameProcess is not null)
        {
            Message("Game running", "Stop the running game before restarting KytyPS5.");
            return;
        }
        _preferences.Save();
        if (LauncherHandoff.Enabled && LauncherHandoff.HandoffDir is { } handoffDir)
        {
            LauncherHandoff.WriteRelaunchRequest(handoffDir, targetAppImage);
            _closing = true;
            Close();
            return;
        }
        try
        {
            Process.Start(new ProcessStartInfo(targetAppImage) { UseShellExecute = false });
            _closing = true;
            Close();
        }
        catch (Exception ex)
        {
            Message("Could not restart automatically", $"Update is installed at:\n{targetAppImage}\n\n{ex.Message}");
        }
    }

    private void PromptHelixFsr4Update()
    {
        if (_updaterBusy) return;
        var latest = _lastUpdateCheck?.Helix?.LatestVersion;
        var sizeStr = _lastUpdateCheck?.Helix is { AssetSize: > 0 } h ? $" ({UpdateService.FormatSize(h.AssetSize)})" : "";
        Confirm(
            latest is not null ? $"Install official HelixSR v{latest} (HLX FSR 4)?" : "Install latest official HelixSR (HLX FSR 4)?",
            $"Downloads the unmodified official HelixSR release{sizeStr} from github.com/lonewolf0622/HelixSR,\n" +
            "verifies SHA-256, and installs HLX FSR 4 (DX12 + Vulkan) plus official license notices.\n" +
            "Subject to the HelixSR Freeware License.",
            "Download & install",
            () => RunHelixUpdateInteractive(zipPath: null, buildDlss: false, noCache: false, dlssDllPath: null, consentNvidia: false));
    }

    private void ShowHelixDlssBuildModal(string? zipPath = null)
    {
        if (_updaterBusy) return;
        var st = _updaterStatus;
        if (st is not null && !st.Proton.Registered)
        {
            Confirm(
                "Proton Wine 11 required",
                "Building HLX DLSS (Model E) requires a registered Proton Wine 11 installation to run Microsoft DXC.\nOpen the Proton 11 selector now?",
                "Select Proton 11",
                ShowProtonPickerModal);
            return;
        }

        var vulkanOn = _preferences.Updates.HelixDlssVulkan;
        var cacheNote = st?.Helix.BuildCachePresent == true
            ? "Existing HelixSR build cache detected (~/.local/share/HelixSR/build-cache): compatible rebuilds reuse cached shaders in seconds."
            : "First-time build compiles shaders locally on this PC and may take several minutes (results are cached for future HelixSR updates).";
        var sourceNote = zipPath is not null
            ? $"• Local HelixSR archive: {Path.GetFileName(zipPath)}\n"
            : "• Official HelixSR release: https://github.com/lonewolf0622/HelixSR/releases (HelixSR Freeware License)\n";
        var desc =
            "HelixSR synthesizes HLX DLSS (Model E) locally on your PC using its own unmodified setup/helixsr_setup.py.\n" +
            sourceNote +
            "• NVIDIA DLSS 310.7.0 DLL: https://github.com/NVIDIA/DLSS/blob/v310.7.0/LICENSE.txt\n" +
            "• Output stays strictly on this PC (never shared or redistributed). Existing helixsr.ini tweaks are preserved.\n" +
            $"• Native Vulkan SPIR-V kernels (--vulkan): {(vulkanOn ? "ON (recommended for KytyPS5)" : "OFF (DX12 only)")}\n" +
            $"• {cacheNote}";

        var stack = BeginModal("Build HLX DLSS (Model E) locally", desc);
        ModalButtons(stack,
            ("Agree & build (download NVIDIA DLSS 310.7.0)", () =>
            {
                CloseModal();
                RunHelixUpdateInteractive(zipPath, buildDlss: true, noCache: false, dlssDllPath: null, consentNvidia: true);
            }),
            ("Use local nvngx_dlss.dll…", () =>
            {
                BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), path =>
                {
                    if (!File.Exists(path)) { Message("Invalid file", "Please choose an existing nvngx_dlss.dll file."); return; }
                    RunHelixUpdateInteractive(zipPath, buildDlss: true, noCache: false, dlssDllPath: path, consentNvidia: false);
                }, files: true, back: () => ShowHelixDlssBuildModal(zipPath));
            }));
        ModalButtons(stack,
            ("Clean rebuild (ignore cache, NVIDIA consent)", () =>
            {
                CloseModal();
                RunHelixUpdateInteractive(zipPath, buildDlss: true, noCache: true, dlssDllPath: null, consentNvidia: true);
            }),
            ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private async void RunHelixUpdateInteractive(
        string? zipPath,
        bool buildDlss,
        bool noCache,
        string? dlssDllPath,
        bool consentNvidia)
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        _updateCts?.Dispose();
        _updateCts = new CancellationTokenSource();
        var cts = _updateCts;
        var title = buildDlss ? "Building HLX DLSS (Model E)" : "Updating HelixSR (HLX FSR 4)";
        var initMsg = buildDlss
            ? "Downloading/verifying official HelixSR and running unmodified helixsr_setup.py…"
            : "Downloading/verifying official HelixSR release…";
        var modal = BeginProgressModal(title, initMsg, cts);
        try
        {
            var progress = new Progress<UpdateProgressEvent>(modal.Apply);
            var res = await UpdateService.UpdateHelixAsync(
                zipPath: zipPath,
                includePrereleases: _preferences.Updates.IncludePrereleases,
                buildDlss: buildDlss,
                vulkan: _preferences.Updates.HelixDlssVulkan,
                noCache: noCache,
                dlssDllPath: dlssDllPath,
                consentNvidia: consentNvidia,
                progress: progress,
                ct: cts.Token);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            RefreshUpdateBadge();
            CloseModal();
            RefreshUpdatesPage(buildDlss ? "UpdatesHelixDlssBuild" : "UpdatesHelixFsr4");
            if (!res.Ok)
            {
                Message(buildDlss ? "HLX DLSS build failed" : "HelixSR update failed", res.Error ?? "Unknown error.");
                return;
            }
            var ver = res.Data is { } d && d.TryGetProperty("version", out var v) ? v.GetString() ?? "" : "";
            var summary = buildDlss
                ? $"HelixSR {ver} HLX FSR 4 and HLX DLSS (Model E) are installed and ready.\nSelect HLX / DLSS (Model E) in Upscaling & Frame Generation."
                : $"HelixSR {ver} HLX FSR 4 (DX12 + Vulkan) and official notices are installed and ready.";
            _saveStatus.Text = "✓  " + summary.Split('\n')[0];
            Message(buildDlss ? "HLX DLSS ready" : "HelixSR updated", summary);
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        catch (Exception ex)
        {
            if (!_closing) { CloseModal(); Message("HelixSR operation failed", ex.Message); }
        }
        finally
        {
            _updaterBusy = false;
        }
    }

    private void ShowProtonPickerModal()
    {
        var st = _updaterStatus;
        var compatible = st?.Proton.Candidates.Where(c => c.Compatible).ToList() ?? [];
        var desc = compatible.Count > 0
            ? "Choose a detected Proton Wine 11 installation below, or browse manually for a Proton files/ folder."
            : "No Proton Wine 11 installations were auto-detected in standard Steam directories. Browse to your Proton 11 files/ folder.";
        var stack = BeginModal("Proton Wine 11 for HelixSR", desc);
        var entries = new StackPanel { Spacing = 8 };
        foreach (var cand in compatible)
        {
            var isCurrent = string.Equals(cand.Path, st?.Proton.Path, StringComparison.Ordinal);
            var label = $"{(isCurrent ? "✓  " : "")}{cand.Name}   ·   {cand.Version}";
            var row = Button(label, () => { CloseModal(); RunRegisterProtonInteractive(cand.Path); });
            row.MinHeight = 56;
            entries.Children.Add(row);
            _modalRows.Add([row]);
        }
        if (entries.Children.Count > 0)
            stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 420 });
        ModalButtons(stack,
            ("Browse for Proton folder…", () =>
                BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile),
                    path => RunRegisterProtonInteractive(path), files: false, back: ShowProtonPickerModal)),
            ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private async void RunRegisterProtonInteractive(string protonPath)
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        try
        {
            var res = await UpdateService.RegisterProtonAsync(protonPath);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            RefreshUpdatesPage("UpdatesProtonSelect");
            if (!res.Ok) Message("Could not register Proton 11", res.Error ?? "Unknown error.");
            else _saveStatus.Text = "✓  Proton Wine 11 registered for HelixSR.";
        }
        finally { _updaterBusy = false; }
    }

    private void ShowLocalHelixImportModal()
    {
        var locals = _updaterStatus?.Tools.LocalReleases ?? [];
        var stack = BeginModal("Import local HelixSR",
            "Choose a locally prepared HelixSR release folder (e.g. from HelixSR Desktop) or browse for an official HelixSR-*.zip / folder.");
        var entries = new StackPanel { Spacing = 8 };
        foreach (var loc in locals)
        {
            var parts = new List<string>();
            if (loc.HasFsr4) parts.Add("FSR 4");
            if (loc.HasDlss) parts.Add(loc.DlssVulkan ? "DLSS Vulkan+DX12" : "DLSS DX12");
            var label = $"{loc.Tag}   ·   {string.Join(" + ", parts)}";
            var row = Button(label, () => { CloseModal(); RunImportHelixDirInteractive(loc.Path); });
            row.MinHeight = 56;
            entries.Children.Add(row);
            _modalRows.Add([row]);
        }
        if (entries.Children.Count > 0)
            stack.Children.Add(new ScrollViewer { Content = entries, MaxHeight = 360 });
        ModalButtons(stack,
            ("Browse for HelixSR ZIP or folder…", () =>
                BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), path =>
                {
                    if (Directory.Exists(path))
                        RunImportHelixDirInteractive(path);
                    else if (File.Exists(path) && path.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
                    {
                        var zStack = BeginModal("Import local HelixSR ZIP",
                            $"Selected: {Path.GetFileName(path)}\n\nChoose whether to install HLX FSR 4 only, or also synthesize HLX DLSS (Model E) locally from this archive.");
                        ModalButtons(zStack,
                            ("Install HLX FSR 4 only", () =>
                            {
                                CloseModal();
                                RunHelixUpdateInteractive(path, buildDlss: false, noCache: false, dlssDllPath: null, consentNvidia: false);
                            }),
                            ("Install + build HLX DLSS…", () => ShowHelixDlssBuildModal(path)),
                            ("Cancel", CloseModal));
                        Focus(_modalRows[0][0]);
                    }
                    else
                        Message("Unsupported selection", "Select an official HelixSR-*.zip file or extracted HelixSR release folder.");
                }, files: true, back: ShowLocalHelixImportModal)),
            ("Cancel", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private async void RunImportHelixDirInteractive(string releaseDir)
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        try
        {
            var res = await UpdateService.ImportHelixDirAsync(releaseDir);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            RefreshUpdateBadge();
            RefreshUpdatesPage("UpdatesHelixImport");
            if (!res.Ok) Message("HelixSR import failed", res.Error ?? "Unknown error.");
            else
            {
                var ver = res.Data is { } d && d.TryGetProperty("version", out var v) ? v.GetString() ?? "" : "";
                _saveStatus.Text = $"✓  Imported HelixSR {ver} from local folder.";
                Message("HelixSR imported", $"Successfully imported HelixSR {ver} from:\n{releaseDir}");
            }
        }
        finally { _updaterBusy = false; }
    }

    private async void RunHelixDlssRollbackInteractive()
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        try
        {
            var res = await UpdateService.RollbackHelixDlssAsync();
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            RefreshUpdatesPage("UpdatesHelixDlssRollback");
            if (!res.Ok) Message("HLX DLSS rollback failed", res.Error ?? "Unknown error.");
            else _saveStatus.Text = "✓  Restored previous HLX DLSS DLL backup.";
        }
        finally { _updaterBusy = false; }
    }

    private void ShowQssrImportModal()
    {
        if (_updaterBusy) return;
        var q = _updaterStatus?.Qssr;
        var desc = q?.Installed == true
            ? $"Current PRX: {q.Path} ({UpdateService.FormatSize(q.Size)})\n" +
              (q.Sha256 is { Length: >= 16 } sha ? $"SHA-256: {sha[..16]}…\n\n" : "\n") +
              "Choose a replacement libScePsmlMfsr2b.prx file, a Control Resonant .zar/.lz4.zar archive, or an unpacked folder."
            : "KytyPS5 does not bundle Sony's libScePsmlMfsr2b.prx for licensing reasons.\n\n" +
              "Select your own libScePsmlMfsr2b.prx file directly, or point to your Control Resonant .zar/.lz4.zar archive or unpacked folder so KytyPS5 can extract and verify it locally.";
        var stack = BeginModal("QSSR (Native ML) — Add PRX", desc);
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        ModalButtons(stack,
            ("Select .prx or .zar file…", () =>
                BrowseFolder(home, path =>
                {
                    if (!File.Exists(path) && !Directory.Exists(path))
                    {
                        Message("Invalid path", "Please choose an existing libScePsmlMfsr2b.prx or Control Resonant .zar/.lz4.zar file.");
                        return;
                    }
                    RunImportQssrInteractive(path);
                }, files: true, back: ShowQssrImportModal)),
            ("Select game folder…", () =>
                BrowseFolder(home, path =>
                {
                    if (!Directory.Exists(path))
                    {
                        Message("Invalid folder", "Please choose an unpacked Control Resonant directory.");
                        return;
                    }
                    RunImportQssrInteractive(path);
                }, files: false, back: ShowQssrImportModal)));
        if (q?.Installed == true)
        {
            ModalButtons(stack,
                ("Remove installed PRX", () => Confirm(
                    "Remove QSSR PRX?",
                    "Deletes your local copy of libScePsmlMfsr2b.prx from KytyPS5-Beta/qssr. You can re-add it anytime.",
                    "Remove",
                    RunRemoveQssrInteractive)),
                ("Cancel", CloseModal));
        }
        else
        {
            ModalButtons(stack, ("Cancel", CloseModal));
        }
        Focus(_modalRows[0][0]);
    }

    private async void RunImportQssrInteractive(string sourcePath)
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        _updateCts?.Dispose();
        _updateCts = new CancellationTokenSource();
        var cts = _updateCts;
        var modal = BeginProgressModal("Importing QSSR PRX", $"Verifying/extracting libScePsmlMfsr2b.prx from {Path.GetFileName(sourcePath)}…", cts);
        try
        {
            var progress = new Progress<UpdateProgressEvent>(modal.Apply);
            var res = await UpdateService.ImportQssrAsync(sourcePath, progress, cts.Token);
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            CloseModal();
            RefreshUpdatesPage("UpdatesQssrImport");
            if (!res.Ok)
            {
                Message("QSSR import failed", res.Error ?? "Could not verify or extract libScePsmlMfsr2b.prx.");
                return;
            }
            _saveStatus.Text = "✓  QSSR (libScePsmlMfsr2b.prx) installed and verified.";
            Message("QSSR ready",
                "Verified libScePsmlMfsr2b.prx has been installed locally.\nSelect QSSR (Native ML) under Upscaling & Frame Generation or in the PS button menu.");
        }
        catch (OperationCanceledException)
        {
            if (!_closing) CloseModal();
        }
        catch (Exception ex)
        {
            if (!_closing) { CloseModal(); Message("QSSR import failed", ex.Message); }
        }
        finally
        {
            _updaterBusy = false;
        }
    }

    private async void RunRemoveQssrInteractive()
    {
        if (_updaterBusy) return;
        _updaterBusy = true;
        try
        {
            var res = await UpdateService.RemoveQssrAsync();
            if (_closing) return;
            _updaterStatus = await UpdateService.GetStatusAsync();
            RefreshUpdatesPage("UpdatesQssrImport");
            if (!res.Ok) Message("Could not remove QSSR PRX", res.Error ?? "Unknown error.");
            else _saveStatus.Text = "✓  Removed local QSSR PRX.";
        }
        finally { _updaterBusy = false; }
    }

    private void ShowReleaseNotesModal(string title, string notes)
    {
        var stack = BeginModal(title, "Official GitHub release notes");
        var box = new TextBox
        {
            Text = notes,
            IsReadOnly = true,
            AcceptsReturn = true,
            TextWrapping = TextWrapping.Wrap,
            FontSize = 16,
            Height = 540,
        };
        stack.Children.Add(box);
        ModalButtons(stack,
            ("Back", CloseModal),
            ("Scroll up", () => box.CaretIndex = Math.Max(0, box.CaretIndex - 800)),
            ("Scroll down", () => box.CaretIndex = Math.Min(box.Text?.Length ?? 0, box.CaretIndex + 800)));
        Focus(_modalRows[0][0]);
    }
}
