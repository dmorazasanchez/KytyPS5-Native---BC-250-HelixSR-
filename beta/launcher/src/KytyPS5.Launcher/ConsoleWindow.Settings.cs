using System.Diagnostics;
using System.Text.Json;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Interactivity;
using Avalonia.Layout;
using Avalonia.Media;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private Game? _settingsGame;
    private readonly List<Button> _categories = [];
    private readonly List<Button> _rows = [];
    private readonly Dictionary<Button, Action<int>> _adjust = [];
    private ContentControl _settingsContent = new();
    private TextBlock _saveStatus = Text("Changes apply on the next launch.", 16, "#9FB2CA");
    private Button? _scopeButton;
    private Dictionary<string, string> _values = [];
    private Dictionary<string, double> _gfxDraft = new(StringComparer.Ordinal);
    private string _gfxLoadedPath = "";
    private bool _gfxDirty;
    private int _category;
    private readonly (string Id, string Title, string Symbol, string Description)[] _groups = [
        ("Display", "Display & Graphics", "◫", "Screen output, native ray tracing and independent game graphics."),
        ("Upscaling", "Upscaling & Frame Generation", "↗", "Image reconstruction, generated frames and supported game corrections."),
        ("Performance", "Performance Profiles", "◇", "Choose a base profile for the consolidated emulator."),
        ("Audio", "Audio & Controller", "♪", "Dashboard audio, DualSense feedback and input."),
        ("Cheats", "Cheats", "✧", "Version-checked cheats for the next game launch."),
        ("Updates", "Updates & HelixSR", "↻", "Check for KytyPS5 and HelixSR updates, configure auto-update, and build HLX DLSS locally."),
        ("Hardware", "Hardware Centre", "⚡", "BC-250 clocks, sensors, memory, throttling, doctor checks and bounded cyan-skillfish-governor controls."),
        ("Converter", "Archive Converter", "⇄", "Convert legal user-owned PS5 dumps between Folder, ZArchive (.zar), and KYL4 (.lz4) with verification."),
        ("Recovery", "Patches & Recovery", "🛡", "Check trusted upstream patches with provenance/rollback, diagnose crashes, Safe Launch, and profile backups."),
        ("Lab", "AutoTune & Graphics Lab", "⚗", "BC-250 measured trace AutoTune, conservative memory/preset tuning with rollback, and A/B screenshot & frametime comparisons."),
        ("Developer", "Developer Settings", "⌘", "Implementation choices, kernel capabilities and reference emulators."),
        ("Launcher", "Appearance & Library", "◉", "Personalize KytyPS5 and manage your game folders."),
        ("Tributes", "Tributes & Credits", "✦", "Read the contributor tributes and find formal software attribution.") ];

    private static string CanonicalGroup(string group) => group switch
    {
        "Graphics" => "Display",
        "Frame Generation" => "Upscaling",
        "Runtime implementations" => "Performance",
        "BC-250 Renderer" or "GPU / Synchronization" or "Patches / Advanced" or "Extra" => "Developer",
        _ => group,
    };

    private static readonly string[] DisplayOptions = ["resolution", "fullscreen", "hdr", "nativeRt", "hideCursor", "noTrophy", "trophySeconds"];
    private static readonly string[] UpscalingOptions = ["upscaler", "upscale_output", "upscale_preset", "framegen", "fg_mode"];
    private static readonly string[] ControllerOptions = ["volume", "vibration", "keyboard", "mic", "lightbar", "keymap", "language"];

    private void ReturnToSetting(string group, string? action = null)
    {
        ShowSettings(_settingsGame, group);
        Focus(_rows.FirstOrDefault(b => action is not null && Equals(b.Name, action)) ?? _rows.FirstOrDefault() ?? _categories[_category]);
    }

    private void ShowSettings(Game? game, string? group = null)
    {
        _audio.Sounds.Request(UiSound.Open);
        _settingsContent = new();
        _saveStatus = Text("Changes apply on the next launch.", 16, "#9FB2CA");
        _page = "settings"; _settingsGame = game; _backdrop.Opacity = .12;
        if (group is not null) _category = Math.Max(0, Array.FindIndex(_groups, g => g.Id == CanonicalGroup(group)));
        _profileInspection = null; _developerCategory = null; _developerSearch = "";
        _values = KytyBridge.Load(game?.TitleId, game?.Path);
        _superkekaVariant = ImplementationSettings.Base(_values) == "superkeka-dev" ? "dev" : "main";
        _categories.Clear();
        var page = new Grid { RowDefinitions = new("106,*,42"), Margin = new(68, 6, 68, 0) };
        var header = new Grid { ColumnDefinitions = new("*,Auto"), ColumnSpacing = 20 };
        var titles = new StackPanel { Spacing = 5 };
        titles.Children.Add(Text("Settings", 42, weight: FontWeight.Light));
        titles.Children.Add(Text(game is null ? "Global defaults  /  Used by games without an override" : game.Name + "  /  Per-game profile", 18, "#A7B9CE"));
        header.Children.Add(titles);
        var scope = Button(game is null && Selected is not null ? "Selected game  →" : "Global defaults  →", () => ShowSettings(game is null ? Selected : null));
        _scopeButton = scope;
        scope.IsEnabled = game is not null || Selected is not null; scope.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(scope, 1); header.Children.Add(scope); page.Children.Add(header);
        var columns = new Grid { ColumnDefinitions = new("345,*"), ColumnSpacing = 38 };
        var navigation = new StackPanel { Spacing = 5 };
        for (var i = 0; i < _groups.Length; i++)
        {
            var index = i;
            var button = Button(_groups[i].Symbol + "   " + _groups[i].Title, () => { SetCategory(index); Focus(_rows.FirstOrDefault()); }, "nav");
            button.FontSize = 20; button.MinHeight = 48; button.Padding = new(16, 9);
            button.Content = new TextBlock { Text = _groups[i].Symbol + "   " + _groups[i].Title, TextWrapping = TextWrapping.Wrap };
            _categories.Add(button); navigation.Children.Add(button);
        }
        var navScroll = new ScrollViewer { Content = navigation };
        columns.Children.Add(navScroll); Grid.SetColumn(_settingsContent, 1); columns.Children.Add(_settingsContent);
        Grid.SetRow(columns, 1); page.Children.Add(columns);
        var footer = new Grid { ColumnDefinitions = new("*,Auto") };
        footer.Children.Add(_saveStatus);
        var back = Button("←  Back to games", () => OpenPage("home"), "nav"); back.FontSize = 17; back.MinHeight = 36; back.Padding = new(10, 0);
        Grid.SetColumn(back, 1); footer.Children.Add(back); Grid.SetRow(footer, 2); page.Children.Add(footer);
        _body.Content = page; SetCategory(_category); Focus(_categories[_category]);
        SetActiveTab(2);
        UpdateHints();
    }

    private void SetCategory(int index)
    {
        var next = Math.Clamp(index, 0, _groups.Length - 1);
        if (next != _category) { _profileInspection = null; _developerCategory = null; _developerSearch = ""; }
        _category = next;
        for (var i = 0; i < _categories.Count; i++) _categories[i].Classes.Set("active", i == _category);
        _rows.Clear(); _adjust.Clear(); _profileGridActions.Clear(); _runtimeTuningHost = null;
        var group = _groups[_category];
        var content = new StackPanel { Spacing = 10, Margin = new(0, 4, 12, 24) };
        content.Children.Add(Text(group.Title, 32, weight: FontWeight.Light));
        content.Children.Add(new TextBlock { Text = group.Description, FontSize = 18, Foreground = Brush("#A7B9CE"), TextWrapping = TextWrapping.Wrap, Margin = new(0, 0, 0, 12) });
        switch (group.Id)
        {
            case "Display":
                AddOptions(content, DisplayOptions);
                content.Children.Add(Text("Independent game graphics", 26, weight: FontWeight.SemiBold));
                AddGameGraphics(content);
                break;
            case "Upscaling":
                content.Children.Add(Note(UpscalerProfiles.Describe(_settingsGame)));
                if (_settingsGame is not null)
                {
                    var menuOv = KytyBridge.LoadMenuOverrides(_settingsGame.TitleId, _settingsGame.Path);
                    if (menuOv.Count > 0)
                    {
                        var desc = string.Join(", ", menuOv.Select(kv =>
                            (kv.Key == "upscaler" ? "Upscaler" : "Frame generation") + " = " + ChoiceLabel(kv.Key, kv.Value)));
                        content.Children.Add(new Border
                        {
                            Background = Brush("#3D2B12"),
                            CornerRadius = new(8),
                            Padding = new(18, 12),
                            Margin = new(0, 0, 0, 8),
                            Child = Text($"In-game PS menu override active ({desc}). It takes precedence over this game's saved profile until changed here or cleared.", 15, "#FFD27D"),
                        });
                        var clearMenu = Setting("Clear in-game PS menu override", "Restore profile",
                            "Removes the saved PS-button menu sidecar (.menu.json) so this game uses the launcher profile below.");
                        clearMenu.Click += (_, _) =>
                        {
                            KytyBridge.ClearMenuOverrides(_settingsGame.TitleId, _settingsGame.Path);
                            _values = KytyBridge.Load(_settingsGame.TitleId, _settingsGame.Path);
                            _saveStatus.Text = "✓  Cleared in-game PS menu override  /  Restored launcher profile";
                            SetCategory(_category);
                            Focus(_rows.FirstOrDefault());
                        };
                        content.Children.Add(clearMenu);
                    }
                }
                else if (Selected is { } selGame)
                {
                    var selMenu = KytyBridge.LoadMenuOverrides(selGame.TitleId, selGame.Path);
                    if (selMenu.Count > 0 || File.Exists(KytyBridge.ProfileFile(selGame.TitleId, selGame.Path)))
                    {
                        content.Children.Add(Note(
                            $"You are editing Global defaults. {selGame.Name} has its own per-game profile" +
                            (selMenu.Count > 0 ? " and an active in-game PS menu override" : "") +
                            " — use 'Selected game →' above to edit that game directly."));
                    }
                }
                var pipe = KytyBridge.ResolveUpscalingDimensions(_values);
                var upLabel = ChoiceLabel("upscaler", _values.GetValueOrDefault("upscaler", "auto"));
                var pipeText = _values.GetValueOrDefault("upscaler", "auto") == "game"
                    ? $"Output pipeline: {pipe.OutputW} × {pipe.OutputH}  ({upLabel} — game's own internal resolution)"
                    : $"Upscaling pipeline: {pipe.Summary}  ({upLabel} · {ChoiceLabel("upscale_preset", _values.GetValueOrDefault("upscale_preset", "dynamic"))})";
                content.Children.Add(new Border
                {
                    Background = Brush("#122436"),
                    CornerRadius = new(8),
                    Padding = new(18, 12),
                    Margin = new(0, 0, 0, 8),
                    Child = Text(pipeText, 16, "#9AD5FF", FontWeight.Medium),
                });
                AddOptions(content, UpscalingOptions);
                var ode = Setting("The Weaver of Light", "Read tribute", "A tribute to Lonewolf0622, creator of HelixSR.");
                ode.Name = "HelixTribute";
                ode.Click += (_, _) => ShowOde("lonewolf0622", () => ReturnToSetting("Upscaling", ode.Name));
                content.Children.Add(ode);
                if ((_settingsGame is null || GameRuntimeTuning.SupportsVersion(_settingsGame.TitleId, _settingsGame.Version)) &&
                    _values.GetValueOrDefault(ImplementationSettings.Backend) == ImplementationSettings.Consolidated &&
                    _values.GetValueOrDefault(ImplementationSettings.LegacyRenderer) != "fast")
                {
                    _runtimeTuningHost = new StackPanel { Spacing = 10 };
                    AddRuntimeTuning(_runtimeTuningHost, _settingsGame);
                    content.Children.Add(_runtimeTuningHost);
                }
                break;
            case "Performance": AddPerformanceProfiles(content); break;
            case "Audio": AddAudioSettings(content); AddOptions(content, ControllerOptions); break;
            case "Cheats":
                AddCheats(content);
                if (_settingsGame is not null) AddOptions(content, ["patch", "addcont"]);
                break;
            case "Updates": AddUpdatesSettings(content); break;
            case "Hardware": AddHardwareSettings(content); break;
            case "Converter": AddConverterSettings(content); break;
            case "Recovery": AddRecoverySettings(content); break;
            case "Lab": AddLabSettings(content); break;
            case "Developer": AddDeveloperSettings(content); break;
            case "Launcher": AddLauncherSettings(content); break;
            case "Tributes":
                var open = Setting("To Those Who Made the Impossible Possible", "Open tributes",
                    "Three minds, three crafts, one extraordinary achievement.");
                open.Click += (_, _) => ShowTributes(fromSettings: true); content.Children.Add(open);
                break;
        }
        _settingsContent.Content = new ScrollViewer { Content = content, HorizontalScrollBarVisibility = Avalonia.Controls.Primitives.ScrollBarVisibility.Disabled };
    }

    private void AddOptions(StackPanel content, IEnumerable<string> ids, bool advanced = false)
    {
        foreach (var id in ids)
        {
            var option = KytyBridge.Options.First(o => o.Id == id);
            var description = Describe(id);
            if (advanced)
            {
                var variable = option.Flag ?? (option.IsEnvironment ? option.Id : "");
                var summary = "Default  " + ChoiceLabel(id, option.Default);
                if (option.Choices is { } choices) summary += "   ·   Values  " + string.Join(" / ", choices.Select(v => ChoiceLabel(id, v)));
                description = string.Join("\n", new[] { description, variable, summary }.Where(s => s.Length > 0));
            }
            var value = _values.GetValueOrDefault(id, option.Default);
            var row = Setting(option.Label, ChoiceLabel(id, value), description);
            if (option.Choices is { Length: > 0 } options)
            {
                void Adjust(int direction)
                {
                    using var operation = _audio.Sounds.Operation();
                    var current = _values.GetValueOrDefault(id, option.Default);
                    var index = Array.IndexOf(options, current);
                    var next = options[(Math.Max(0, index) + direction + options.Length) % options.Length];
                    if (!SaveValue(id, next)) return;
                    UpdateRowValue(row, ChoiceLabel(id, next));
                    _audio.Sounds.Request(option.Boolean || options.Length == 2 && options.All(c => c is "0" or "1")
                        ? next == "1" ? UiSound.Enable : UiSound.Disable : UiSound.Confirm);
                }
                _adjust[row] = Adjust; row.Click += (_, _) => Adjust(1);
            }
            else row.Click += (_, _) => EditOption(id, option.Label);
            content.Children.Add(row);
        }
    }

    private static Border Note(string message) => new() { Background = Brush("#162B40"), CornerRadius = new(8), Padding = new(20, 16), Margin = new(0, 0, 0, 9), Child = Text(message, 16, "#BED9F4") };

    private Button Setting(string title, string value, string description = "", bool interactive = true)
    {
        var grid = new Grid { ColumnDefinitions = new("*,275"), ColumnSpacing = 22 };
        var labels = new StackPanel { Spacing = 6, VerticalAlignment = VerticalAlignment.Center };
        labels.Children.Add(Text(title, 22));
        if (description.Length > 0) labels.Children.Add(Text(description, 15, "#A4B5CA"));
        grid.Children.Add(labels);
        var state = Text(value + "  ›", 21, "#BBDFFF", FontWeight.Medium);
        state.TextAlignment = TextAlignment.Right; Grid.SetColumn(state, 1); grid.Children.Add(state);
        var row = Button("", () => { }, "setting");
        if (!interactive) row.Classes.Add("readOnly");
        row.Content = grid; row.Tag = state;
        Avalonia.Automation.AutomationProperties.SetName(row, title);
        _rows.Add(row); return row;
    }
    private static void UpdateRowValue(Button row, string value) { if (row.Tag is TextBlock text) text.Text = value + "  ›"; }

    private bool SaveValue(string key, string value)
    {
        try
        {
            var menuKey = key switch
            {
                "upscaler" => "upscaler",
                "framegen" or "fg_mode" => "framegen",
                _ => null,
            };
            var refreshUpscaling = false;
            if (_settingsGame is not null && key is "upscale_preset" or "upscale_output")
            {
                // If an earlier in-game PS menu sidecar pinned upscaler="game", tuning HLX preset/output
                // from the launcher should clear that stale override whenever the saved profile wants HLX.
                var menuOv = KytyBridge.LoadMenuOverrides(_settingsGame.TitleId, _settingsGame.Path);
                if (menuOv.TryGetValue("upscaler", out var ovUp) && ovUp == "game")
                {
                    menuKey = "upscaler";
                    refreshUpscaling = true;
                }
            }
            KytyBridge.UpdateProfile(_settingsGame?.TitleId, _settingsGame?.Path, values => values[key] = value,
                clearMenuPreferences: false, menuSetting: menuKey);
            _values = KytyBridge.Load(_settingsGame?.TitleId, _settingsGame?.Path);
            _values[key] = value;
            _saveStatus.Text = refreshUpscaling
                ? "✓  Saved  /  Cleared stale PS-menu TAA override (applies on next launch)"
                : "✓  Saved  /  Applies on the next launch";
            var refreshCategory = refreshUpscaling ||
                (_groups[_category].Id == "Upscaling" && key is "upscaler" or "upscale_output" or "upscale_preset");
            if (refreshCategory)
            {
                var rowIdx = _rows.FindIndex(r => Equals(Avalonia.Automation.AutomationProperties.GetName(r),
                    KytyBridge.Options.FirstOrDefault(o => o.Id == key)?.Label));
                SetCategory(_category);
                if (rowIdx >= 0 && rowIdx < _rows.Count) Focus(_rows[rowIdx]);
            }
            return true;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Message("Could not save setting", e.Message); return false;
        }
    }

    private void EditOption(string id, string title)
    {
        EditText(title, _values.GetValueOrDefault(id, ""), value =>
        {
            SaveValue(id, value); SetCategory(_category); Focus(_rows.FirstOrDefault());
        }, id is "keymap" or "extraArguments" or "extraEnvironment",
            id is "patch" or "addcont" or "shaderFolder" or "bufferFolder" or "printfFolder");
    }

    private void AddGameGraphics(StackPanel content)
    {
        if (_settingsGame is null)
        {
            if (Selected is { } selected)
            {
                content.Children.Add(Note("Game graphics settings are independent per title and executable version. Open the selected game's profile below."));
                var manage = Setting(selected.Name, "Open game graphics", selected.TitleId + "  /  " + selected.Version);
                manage.Click += (_, _) => ShowSettings(selected, "Graphics");
                content.Children.Add(manage);
            }
            else
            {
                content.Children.Add(Note("Select a game in your library to configure its independent graphics settings."));
            }
            return;
        }

        var profile = GameGraphicsSettings.FindProfile(_settingsGame.TitleId, _settingsGame.Version);
        if (profile is null)
        {
            var titleMatch = GameGraphicsSettings.FindProfileForTitle(_settingsGame.TitleId);
            var msg = titleMatch is not null
                ? $"Installed {_settingsGame.Name} ({_settingsGame.TitleId}) is version {_settingsGame.Version}; verified graphics settings require version {titleMatch.Version}. No unverified controls are exposed."
                : $"No verified graphics settings profile exists for {_settingsGame.Name} ({_settingsGame.TitleId} {_settingsGame.Version}).";
            content.Children.Add(Note(msg));
            return;
        }

        var configPath = GameGraphicsSettings.ConfigPath(_settingsGame.TitleId, _settingsGame.Path);
        if (!string.Equals(_gfxLoadedPath, configPath, StringComparison.Ordinal))
        {
            _gfxDraft = GameGraphicsSettings.LoadOverrides(profile, configPath);
            _gfxLoadedPath = configPath;
            _gfxDirty = false;
        }

        var runtimeStatus = GameGraphicsSettings.LoadRuntimeStatus(profile, configPath);
        var conflicts = GameGraphicsSettings.DetectConflicts(profile, _values.GetValueOrDefault("patch"));
        var hasLastWorking = File.Exists(GameGraphicsSettings.LastWorkingPath(configPath));
        var hasPendingRestart = profile.Settings.Any(def =>
            def.ApplyMode != GraphicsApplyMode.Live &&
            (_gfxDraft.ContainsKey(def.Id) ||
             (runtimeStatus?.Settings.TryGetValue(def.Id, out var rs) == true && rs.PendingRestart)));

        var headerText = $"{profile.GameName}  ·  {profile.TitleId}  ·  v{profile.Version}  —  " +
                         $"Shared with the in-game PS menu ({profile.Settings.Count} verified settings). " +
                         "Live settings apply in-game on the next frame boundary; Restart settings apply on game launch.";
        content.Children.Add(Note(headerText));

        if (hasPendingRestart)
        {
            content.Children.Add(new Border
            {
                Background = Brush("#3D2B12"),
                CornerRadius = new(8),
                Padding = new(18, 12),
                Margin = new(0, 0, 0, 8),
                Child = Text("PENDING RESTART: One or more Restart-required graphics settings are modified and will take effect on the next game launch.", 15, "#FFD27D"),
            });
        }

        var summaryNote = !string.IsNullOrEmpty(conflicts.Summary) ? conflicts.Summary : runtimeStatus?.ConflictSummary ?? "";
        if (!string.IsNullOrEmpty(summaryNote))
        {
            content.Children.Add(new Border
            {
                Background = Brush("#2A2438"),
                CornerRadius = new(8),
                Padding = new(18, 12),
                Margin = new(0, 0, 0, 8),
                Child = Text(summaryNote, 15, "#D9C7FF"),
            });
        }

        foreach (var category in profile.Categories)
        {
            var catSettings = profile.Settings.Where(s => s.Category == category).ToList();
            if (catSettings.Count == 0) continue;
            content.Children.Add(new TextBlock
            {
                Text = category.ToUpperInvariant(),
                FontSize = 14,
                FontWeight = FontWeight.SemiBold,
                Foreground = Brush("#7FB6FF"),
                Margin = new(4, 12, 0, 2),
            });

            foreach (var def in catSettings)
            {
                GraphicsRuntimeStatusItem? st = null;
                runtimeStatus?.Settings.TryGetValue(def.Id, out st);
                var verifiedOriginal = GameGraphicsSettings.ResolveVerifiedOriginal(def, runtimeStatus);
                var hasOverride = _gfxDraft.TryGetValue(def.Id, out var currentVal);
                var conflictReason = conflicts.SettingConflicts.GetValueOrDefault(def.Id)
                    ?? (st?.Conflict == true ? st.ConflictReason : null);
                var isConflict = !string.IsNullOrEmpty(conflictReason);

                var row = BuildGraphicsSettingRow(def, hasOverride, currentVal, verifiedOriginal, st, conflictReason);
                if (!isConflict)
                {
                    void Step(int direction)
                    {
                        using var operation = _audio.Sounds.Operation();
                        var has = _gfxDraft.TryGetValue(def.Id, out var cur);
                        var baseVal = has ? cur
                            : verifiedOriginal.HasValue ? verifiedOriginal.Value
                            : st?.EffectiveKnown == true && st.EffectiveValue.HasValue ? st.EffectiveValue.Value
                            : def.StepSeed;

                        double next;
                        if (def.Kind == GraphicsControlKind.Toggle)
                        {
                            next = baseVal >= 0.5 ? 0.0 : 1.0;
                        }
                        else if (def.Kind == GraphicsControlKind.Selector)
                        {
                            var count = Math.Max(1, def.Choices?.Length ?? 1);
                            var idx = Math.Clamp((int)Math.Round(baseVal), 0, count - 1);
                            next = (idx + (direction > 0 ? 1 : count - 1)) % count;
                        }
                        else
                        {
                            next = GameGraphicsSettings.Clamp(def, baseVal + direction * def.Step);
                        }

                        if (profile.TitleId == "PPSA26344" && def.Id == "ladder_preset")
                        {
                            foreach (var cid in new[] { "lod_scale", "dynamic_detail_reduce", "sun_shadow_views_delta", "small_caster_cull" })
                                _gfxDraft.Remove(cid);
                        }
                        if (def.ApplyMode != GraphicsApplyMode.Live &&
                            verifiedOriginal.HasValue &&
                            GameGraphicsSettings.ValuesEqual(def, next, verifiedOriginal.Value))
                        {
                            _gfxDraft.Remove(def.Id);
                        }
                        else
                        {
                            _gfxDraft[def.Id] = next;
                        }
                        _gfxDirty = true;
                        _saveStatus.Text = $"Staged {def.Label} — select Apply Changes or Save Custom Configuration.";
                        _audio.Sounds.Request(def.Kind == GraphicsControlKind.Toggle
                            ? (next >= 0.5 ? UiSound.Enable : UiSound.Disable)
                            : UiSound.Confirm);
                        var idxFocus = _rows.IndexOf(row);
                        SetCategory(_category);
                        Focus(_rows.ElementAtOrDefault(idxFocus));
                    }
                    _adjust[row] = Step;
                    row.Click += (_, _) => Step(1);
                }
                content.Children.Add(row);
            }
        }

        content.Children.Add(new TextBlock
        {
            Text = "ACTIONS",
            FontSize = 14,
            FontWeight = FontWeight.SemiBold,
            Foreground = Brush("#7FB6FF"),
            Margin = new(4, 14, 0, 2),
        });

        var applyRow = Setting("Apply Changes", _gfxDirty ? "Apply pending" : "Up to date",
            "Commits staged per-game graphics settings to the shared configuration file.");
        applyRow.Click += (_, _) =>
        {
            try
            {
                GameGraphicsSettings.SaveOverrides(profile, configPath, _gfxDraft, updateLastWorkingIfMissing: false);
                _gfxDirty = false;
                var restartNeeded = profile.Settings.Any(s => s.ApplyMode != GraphicsApplyMode.Live && _gfxDraft.ContainsKey(s.Id));
                _saveStatus.Text = restartNeeded
                    ? "✓  Applied — restart-required settings take effect on the next game launch."
                    : "✓  Applied — shared with the in-game PS menu.";
                _audio.Sounds.Request(UiSound.Confirm);
                var idx = _rows.IndexOf(applyRow); SetCategory(_category); Focus(_rows.ElementAtOrDefault(idx));
            }
            catch (Exception e) { Message("Could not apply graphics settings", e.Message); }
        };
        content.Children.Add(applyRow);

        var saveRow = Setting("Save Custom Configuration", _gfxDraft.Count > 0 ? $"{_gfxDraft.Count} override(s)" : "Default",
            "Persists your custom profile to the shared per-game configuration used by both launcher and PS menu.");
        saveRow.Click += (_, _) =>
        {
            try
            {
                GameGraphicsSettings.SaveOverrides(profile, configPath, _gfxDraft, updateLastWorkingIfMissing: true);
                _gfxDirty = false;
                _saveStatus.Text = "✓  Saved custom graphics configuration (shared with PS menu).";
                _audio.Sounds.Request(UiSound.Confirm);
                var idx = _rows.IndexOf(saveRow); SetCategory(_category); Focus(_rows.ElementAtOrDefault(idx));
            }
            catch (Exception e) { Message("Could not save graphics configuration", e.Message); }
        };
        content.Children.Add(saveRow);

        var restoreRow = Setting("Restore Defaults", _gfxDraft.Count > 0 ? "Restore originals" : "Using defaults",
            "Clears custom overrides and restores every setting to the game's verified original values.");
        restoreRow.Click += (_, _) => Confirm(
            "Restore verified original graphics settings?",
            $"All custom graphics overrides for {profile.GameName} will be cleared so the game uses its verified original values.",
            "Restore Defaults",
            () =>
            {
                try
                {
                    GameGraphicsSettings.RestoreDefaults(profile, configPath);
                    _gfxDraft.Clear();
                    _gfxDirty = false;
                    _saveStatus.Text = "✓  Restored verified original game graphics settings.";
                    SetCategory(_category);
                    Focus(_rows.FirstOrDefault());
                }
                catch (Exception e) { Message("Could not restore defaults", e.Message); }
            });
        content.Children.Add(restoreRow);

        var recoverRow = Setting("Recover Last Known Working", hasLastWorking ? "Available" : "None yet",
            "Restores the last verified working graphics configuration snapshot saved after a stable run.");
        recoverRow.Click += (_, _) =>
        {
            if (GameGraphicsSettings.TryRecoverLastWorking(profile, configPath, out var recovered, out var msg))
            {
                _gfxDraft = recovered;
                _gfxDirty = false;
                _saveStatus.Text = "✓  " + msg;
                _audio.Sounds.Request(UiSound.Confirm);
                SetCategory(_category);
                Focus(_rows.FirstOrDefault());
            }
            else
            {
                _saveStatus.Text = msg;
                Message("Last known working configuration", msg);
            }
        };
        content.Children.Add(recoverRow);
    }

    private Button BuildGraphicsSettingRow(
        GraphicsSettingDefinition def,
        bool hasOverride,
        double currentVal,
        double? verifiedOriginal,
        GraphicsRuntimeStatusItem? runtimeStatus,
        string? conflictReason)
    {
        var isConflict = !string.IsNullOrEmpty(conflictReason);
        var grid = new Grid { ColumnDefinitions = new("*,275"), ColumnSpacing = 22 };
        var left = new StackPanel { Spacing = 5, VerticalAlignment = VerticalAlignment.Center };

        // Title + Mode / Conflict Badge
        var titleLine = new WrapPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
        titleLine.Children.Add(Text(def.Label, 20));
        var (badgeText, badgeBg, badgeFg) = isConflict
            ? ("CONFLICT", "#5C1E26", "#FFB8C0")
            : def.ApplyMode == GraphicsApplyMode.Live
                ? ("LIVE", "#163A2B", "#8AF0B8")
                : def.ApplyMode == GraphicsApplyMode.ReloadRequired
                    ? ("RELOAD", "#3B3116", "#FFE08A")
                    : ("RESTART", "#3B2814", "#FFC37A");
        titleLine.Children.Add(new Border
        {
            Background = Brush(badgeBg),
            CornerRadius = new(4),
            Padding = new(8, 2), Margin = new(10, 0, 0, 0),
            VerticalAlignment = VerticalAlignment.Center,
            Child = Text(badgeText, 12, badgeFg, FontWeight.SemiBold),
        });
        left.Children.Add(titleLine);

        if (def.Description.Length > 0)
            left.Children.Add(Text(def.Description, 14, "#A4B5CA"));

        if (isConflict)
        {
            left.Children.Add(Text("Conflict: " + conflictReason, 14, "#FF9CA8"));
        }
        else if (def.Kind is GraphicsControlKind.Toggle or GraphicsControlKind.Selector)
        {
            // Inline option pills: ALWAYS append (Default) to the verified original option, even when another is selected!
            var optionStrip = new WrapPanel { Orientation = Orientation.Horizontal, Margin = new(0, 3, 0, 0) };
            var count = def.Kind == GraphicsControlKind.Toggle ? 2 : (def.Choices?.Length ?? 0);
            int? activeIdx = hasOverride ? (int)Math.Round(currentVal)
                : verifiedOriginal.HasValue ? (int)Math.Round(verifiedOriginal.Value)
                : runtimeStatus?.EffectiveKnown == true && runtimeStatus.EffectiveValue.HasValue
                    ? (int)Math.Round(runtimeStatus.EffectiveValue.Value)
                : null;

            for (var i = 0; i < count; i++)
            {
                var isSelected = activeIdx.HasValue && activeIdx.Value == i;
                var label = GameGraphicsSettings.FormatOptionLabel(def, i, verifiedOriginal);
                optionStrip.Children.Add(new Border
                {
                    Background = Brush(isSelected ? "#264B73" : "#111B29"),
                    BorderBrush = Brush(isSelected ? "#7FB6FF" : "#28394F"),
                    BorderThickness = new(1),
                    CornerRadius = new(5),
                    Padding = new(9, 3),
                    Margin = new(0, 0, 6, 4),
                    Child = Text(label, 13, isSelected ? "#FFFFFF" : "#9BB0C9", isSelected ? FontWeight.SemiBold : FontWeight.Normal),
                });
            }
            left.Children.Add(optionStrip);
        }
        else
        {
            // Visual slider track with labeled verified original tick mark!
            var span = Math.Max(1e-6, def.MaxValue - def.MinValue);
            var displayVal = hasOverride ? currentVal
                : verifiedOriginal.HasValue ? verifiedOriginal.Value
                : runtimeStatus?.EffectiveKnown == true && runtimeStatus.EffectiveValue.HasValue ? runtimeStatus.EffectiveValue.Value
                : def.StepSeed;
            var curFrac = Math.Clamp((displayVal - def.MinValue) / span, 0.0, 1.0);

            const double trackWidth = 340.0;
            var trackCanvas = new Canvas { Width = trackWidth, Height = 18, Margin = new(0, 4, 0, 0), HorizontalAlignment = HorizontalAlignment.Left };
            var bgBar = new Border { Width = trackWidth, Height = 6, Background = Brush("#243448"), CornerRadius = new(3) };
            Canvas.SetTop(bgBar, 6);
            trackCanvas.Children.Add(bgBar);

            var fillBar = new Border { Width = Math.Max(4.0, trackWidth * curFrac), Height = 6, Background = Brush("#6DB3FF"), CornerRadius = new(3) };
            Canvas.SetTop(fillBar, 6);
            trackCanvas.Children.Add(fillBar);

            if (verifiedOriginal.HasValue)
            {
                var origFrac = Math.Clamp((verifiedOriginal.Value - def.MinValue) / span, 0.0, 1.0);
                var tick = new Border { Width = 3, Height = 16, Background = Brush("#FFD86B"), CornerRadius = new(1) };
                Canvas.SetLeft(tick, Math.Clamp(trackWidth * origFrac - 1.5, 0, trackWidth - 3));
                Canvas.SetTop(tick, 1);
                trackCanvas.Children.Add(tick);
            }

            var thumb = new Border { Width = 12, Height = 12, Background = Brush("#FFFFFF"), CornerRadius = new(6) };
            Canvas.SetLeft(thumb, Math.Clamp(trackWidth * curFrac - 6, 0, trackWidth - 12));
            Canvas.SetTop(thumb, 3);
            trackCanvas.Children.Add(thumb);

            left.Children.Add(trackCanvas);
            var rangeStr = $"{GameGraphicsSettings.FormatRawValue(def, def.MinValue)} .. {GameGraphicsSettings.FormatRawValue(def, def.MaxValue)}";
            if (verifiedOriginal.HasValue)
                rangeStr += $"   ·   Original tick: {GameGraphicsSettings.FormatRawValue(def, verifiedOriginal.Value)} (Default)";
            left.Children.Add(Text(rangeStr, 13, verifiedOriginal.HasValue ? "#E8CE82" : "#8EA2BA"));
        }

        if (runtimeStatus?.EffectiveKnown == true && !string.IsNullOrEmpty(runtimeStatus.EffectiveLabel))
        {
            var effText = "Last effective value: " + runtimeStatus.EffectiveLabel +
                          (runtimeStatus.Overwritten ? "  (OVERWRITTEN BY GAME)" : "");
            left.Children.Add(Text(effText, 13, runtimeStatus.Overwritten ? "#FFB969" : "#8BC7B0"));
        }

        grid.Children.Add(left);

        var rightValue = isConflict
            ? "Conflict"
            : GameGraphicsSettings.FormatSelectedValue(def, hasOverride, currentVal, verifiedOriginal);
        var state = Text(rightValue + (isConflict ? "" : "  ›"), 19, isConflict ? "#FF9CA8" : "#BBDFFF", FontWeight.Medium);
        state.TextAlignment = TextAlignment.Right;
        state.VerticalAlignment = VerticalAlignment.Center;
        Grid.SetColumn(state, 1);
        grid.Children.Add(state);

        var row = Button("", () => { }, "setting");
        row.Content = grid;
        row.Tag = state;
        _rows.Add(row);
        return row;
    }

    private void AddCheats(StackPanel content)
    {
        if (_settingsGame is null && Selected is { } selected)
        {
            content.Children.Add(Note("Cheats are configured per game. Open the selected game's cheat controls below."));
            var manage = Setting(selected.Name, "Manage cheats", selected.TitleId + "  /  " + selected.Version);
            manage.Click += (_, _) => ShowSettings(selected, "Cheats"); content.Children.Add(manage); return;
        }
        if (_settingsGame is { TitleId: "PPSA38500", Version: "01.002.001" })
            AddBasicMenu(content);
        var controls = new KytyCheatControls(_settingsGame?.TitleId, _settingsGame?.Path, _values.GetValueOrDefault("patch"));
        var stack = (controls.Tab.Content as ScrollViewer)?.Content as StackPanel;
        if (stack is null) return;
        var choices = stack.Children.OfType<CheckBox>().ToList();
        if (choices.Count == 0)
        {
            foreach (var text in stack.Children.OfType<TextBlock>().Skip(1)) content.Children.Add(Note(text.Text ?? ""));
            return;
        }
        content.Children.Add(Note("Cheat changes are saved for the next launch. Multi-byte hooks require a full game restart."));
        foreach (var check in choices)
        {
            var row = Setting(check.Content?.ToString() ?? "Cheat", check.IsChecked == true ? "On" : "Off");
            void Toggle(int direction)
            {
                using var operation = _audio.Sounds.Operation();
                check.IsChecked = check.IsChecked != true;
                _audio.Sounds.Request(check.IsChecked == true ? UiSound.Enable : UiSound.Disable);
                if (!controls.Save(out var error)) { Message("Could not save cheats", error); return; }
                var index = _rows.IndexOf(row); SetCategory(_category); Focus(_rows.ElementAtOrDefault(index));
            }
            row.Click += (_, _) => Toggle(1); _adjust[row] = Toggle; content.Children.Add(row);
        }
    }

    private void AddBasicMenu(StackPanel content)
    {
        const string digest = "700ea24e22e691fc046ef12bb56c13d935a28ae59722c0c3edaa20bab8c2b9ee";
        const string url = "https://github.com/OnlyMoisties/basic-menu-src/releases/download/v1.1-2026-11-26/BasicMenu.prx";
        var data = Environment.GetEnvironmentVariable("KYTYPS5_DATA_ROOT")
            ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share", "KytyPS5-Beta");
        var target = Path.Combine(data, "trainers", "PPSA38500", "BasicMenu.prx");
        bool Installed()
        {
            try { return File.Exists(target) && new FileInfo(target).Length == 221265 &&
                Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(File.ReadAllBytes(target)))
                    .Equals(digest, StringComparison.OrdinalIgnoreCase); }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return false; }
        }
        content.Children.Add(Note("Optional BasicMenu v1.1 by XeMo / OnlyMoisties (github.com/OnlyMoisties/basic-menu-src). Offline story mode only. R3 + Right. Experimental; Vehicle God Mode is repair-only. Back up saves."));
        var install = Setting("Install verified BasicMenu", Installed() ? "Installed" : "Download");
        install.Click += async (_, _) =>
        {
            install.IsEnabled = false;
            string? temp = null;
            try
            {
                using var http = new System.Net.Http.HttpClient { Timeout = TimeSpan.FromSeconds(45) };
                using var response = await http.GetAsync(url, System.Net.Http.HttpCompletionOption.ResponseHeadersRead);
                response.EnsureSuccessStatusCode();
                if (response.Content.Headers.ContentLength is long length && length != 221265)
                    throw new IOException("Unexpected plugin size.");
                using var input = await response.Content.ReadAsStreamAsync();
                var bytes = new byte[221266];
                int read = 0;
                while (read < bytes.Length)
                {
                    int n = await input.ReadAsync(bytes.AsMemory(read));
                    if (n == 0) break;
                    read += n;
                }
                if (read != 221265 || !Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(bytes.AsSpan(0, read)))
                    .Equals(digest, StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Plugin integrity verification failed.");
                Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                temp = target + "." + Guid.NewGuid().ToString("N") + ".new";
                await File.WriteAllBytesAsync(temp, bytes[..read]);
                File.Move(temp, target, true);
                UpdateRowValue(install, "Installed");
                Message("BasicMenu installed", "Original verified release by XeMo. Enable it below for the next launch.");
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException or System.Net.Http.HttpRequestException or TaskCanceledException)
            { Message("BasicMenu setup failed", e.Message); }
            finally
            {
                if (temp is not null) { try { File.Delete(temp); } catch (IOException) { } }
                install.IsEnabled = true;
            }
        };
        content.Children.Add(install);
        var enable = Setting("BasicMenu (offline)", _values.GetValueOrDefault("basic_menu") == "true" ? "On" : "Off");
        void Toggle(int _)
        {
            bool next = _values.GetValueOrDefault("basic_menu") != "true";
            if (next && !Installed()) { Message("Install BasicMenu first", "Download and verify the original plugin above."); return; }
            if (SaveValue("basic_menu", next ? "true" : "false")) UpdateRowValue(enable, next ? "On" : "Off");
        }
        enable.Click += (_, _) => Toggle(1);
        _adjust[enable] = Toggle;
        content.Children.Add(enable);
    }

    private void AddLauncherSettings(StackPanel content)
    {
        void Choice(string title, Func<string> read, Action<int> change, string description = "")
        {
            var row = Setting(title, read(), description);
            void Adjust(int direction)
            {
                using var operation = _audio.Sounds.Operation();
                change(direction); _preferences.Save(); UpdateRowValue(row, read());
                _audio.Sounds.Request(read() == "On" ? UiSound.Enable : read() == "Off" ? UiSound.Disable : UiSound.Confirm);
            }
            row.Click += (_, _) => Adjust(1); _adjust[row] = Adjust; content.Children.Add(row);
        }
        Choice("Launcher theme", () => _preferences.Theme, direction =>
        {
            var themes = new[] { "Midnight", "Graphite", "OLED" };
            _preferences.Theme = themes[(Array.IndexOf(themes, _preferences.Theme) + direction + 3) % 3]; ApplyTheme();
        });
        Choice("Fullscreen launcher", () => _preferences.Fullscreen ? "On" : "Off", _ =>
        {
            _preferences.Fullscreen = !_preferences.Fullscreen; WindowState = _preferences.Fullscreen ? WindowState.FullScreen : WindowState.Maximized;
        }, "F11 also toggles fullscreen.");
        Choice("Game title music", () => _preferences.PlayTitleMusic ? "On" : "Off", _ => { _preferences.PlayTitleMusic = !_preferences.PlayTitleMusic; PlayMusic(); });
        Choice("Title music volume", () => _preferences.MusicVolume + "%", direction => { _preferences.MusicVolume = Math.Clamp(_preferences.MusicVolume + direction * 5, 0, 100); PlayMusic(); });
        var add = Setting("Add a game folder", "Browse", "Choose a game install or a folder containing game installs.");
        add.Click += (_, _) => BrowseFolder(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), AddFolder); content.Children.Add(add);
        var refresh = Setting("Refresh library", "Scan folders"); refresh.Click += async (_, _) => await ReloadLibrary(); content.Children.Add(refresh);
        foreach (var folder in _preferences.GameFolders)
        {
            var row = Setting(System.IO.Path.GetFileName(folder), "Remove folder", folder);
            row.Click += (_, _) => Confirm("Remove library folder?", "The game files will stay on disk.\n" + folder, "Remove folder", async () => { _preferences.GameFolders.Remove(folder); _preferences.Save(); await ReloadLibrary(); });
            content.Children.Add(row);
        }
    }

    private void ApplyTheme()
    {
        _scene.Background = Brush(_preferences.Theme == "OLED" ? "#000000" : _preferences.Theme == "Graphite" ? "#191C22" : "#080D16");
        if (_preferences.Theme == "OLED") _backdrop.Opacity = _page == "settings" ? .05 : .65;
    }

    private void NavigateSettings(PadAction action)
    {
        if (action is PadAction.Previous or PadAction.Next)
        {
            SetCategory(Math.Clamp(_category + (action == PadAction.Next ? 1 : -1), 0, _groups.Length - 1)); Focus(_categories[_category]); return;
        }
        var focused = FocusManager?.GetFocusedElement() as Button;
        var nav = _categories.IndexOf(focused!);
        var index = _rows.IndexOf(focused!);
        if (action == PadAction.Back)
        {
            if (_profileInspection is not null) { _profileInspection = null; RefreshSettingsFocus(); return; }
            if (_developerCategory is not null || _developerSearch.Length > 0) { _developerCategory = null; _developerSearch = ""; RefreshSettingsFocus(); return; }
            if (index >= 0) Focus(_categories[_category]); else OpenPage("home");
            return;
        }
        if (NavigateTabs(action, _categories[_category])) return;
        if (nav >= 0)
        {
            if (action is PadAction.Up or PadAction.Down)
            {
                if (nav == 0 && action == PadAction.Up) { Focus(_scopeButton); return; }
                SetCategory(Math.Clamp(nav + (action == PadAction.Down ? 1 : -1), 0, _groups.Length - 1)); Focus(_categories[_category]);
            }
            else if (action is PadAction.Accept or PadAction.Right) Focus(_rows.FirstOrDefault());
            else if (action == PadAction.Left) Focus(_tabs[2]);
        }
        else if (index >= 0)
        {
            if (NavigateProfileGrid(focused!, action)) return;
            if (action is PadAction.Up or PadAction.Down) Focus(_rows[Math.Clamp(index + (action == PadAction.Down ? 1 : -1), 0, _rows.Count - 1)]);
            else if (action is PadAction.Left or PadAction.Right)
            {
                if (_adjust.TryGetValue(focused!, out var adjust)) adjust(action == PadAction.Right ? 1 : -1);
                else if (action == PadAction.Left) Focus(_categories[_category]);
            }
            else if (action == PadAction.Accept) focused?.RaiseEvent(new RoutedEventArgs(Avalonia.Controls.Button.ClickEvent));
        }
        else
        {
            if (action == PadAction.Accept) focused?.RaiseEvent(new RoutedEventArgs(Avalonia.Controls.Button.ClickEvent));
            else if (action == PadAction.Down || action == PadAction.Right) Focus(_categories[_category]);
            else if (action == PadAction.Left) Focus(_tabs[1]);
        }
    }

    internal static (string Detail, string Group) FrameGenerationSummary(IReadOnlyDictionary<string, string> values)
    {
        var lossless = values.GetValueOrDefault("fg_mode", "off");
        return lossless is "fixed" or "adaptive"
            ? ("Lossless Scaling  ·  " + ChoiceLabel("fg_mode", lossless), "Frame Generation")
            : (ChoiceLabel("framegen", values.GetValueOrDefault("framegen", "auto")), "Upscaling");
    }

    private static string ChoiceLabel(string id, string value) => (id, value) switch
    {
        (_, "inherit") => "Preset default",
        ("hdr", "auto") => "Automatic", ("hdr", "1") => "On", ("hdr", "0") => "Off",
        ("upscaler", "auto") => "Automatic  ·  HLX / FSR 4 when supported",
        ("upscaler", "game") => "Game default", ("upscaler", "hlx_fsr4") => "HLX / FSR 4", ("upscaler", "hlx_dlss_e") => "HLX / DLSS (Model E)",
        ("upscale_preset", "dynamic") => "Dynamic", ("upscale_preset", "dlaa") => "Native / DLAA",
        ("upscale_preset", "ultra_quality") => "Ultra quality  ·  1.3×",
        ("upscale_preset", "quality") => "Quality  ·  1.5×", ("upscale_preset", "balanced") => "Balanced  ·  1.7×",
        ("upscale_preset", "performance") => "Performance  ·  2×", ("upscale_preset", "ultra_performance") => "Ultra performance  ·  3×",
        ("upscale_output", "display") => "Use display resolution",
        ("upscale_output", "3840x2160") => "3840 × 2160  (4K)",
        ("upscale_output", "3200x1800") => "3200 × 1800  (1800p)",
        ("upscale_output", "2560x1440") => "2560 × 1440  (1440p)",
        ("upscale_output", "1920x1080") => "1920 × 1080  (1080p)",
        ("framegen", "off") => "Off", ("framegen", "fsr3") => "FSR 3  ·  2×", ("framegen", "auto") => "Automatic  ·  FSR 3 2× when supported",
        ("fg_mode", "off") => "Off", ("fg_mode", "fixed") => "Fixed 2×", ("fg_mode", "adaptive") => "Adaptive 60 FPS",
        ("archive_reader", "fast") => "Parallel (Zstd / KYL4)", ("archive_reader", "compatibility") => "Compatibility (serial)",
        ("zswap_shrinker", "auto") => "Auto", ("zswap_shrinker", "enabled") => "Enabled", ("zswap_shrinker", "disabled") => "Disabled",
        ("KYTY_THREAD_LAYOUT", "1") => "PS5 layout (default)", ("KYTY_THREAD_LAYOUT", "host") => "Host split (0-12 / 13-15)", ("KYTY_THREAD_LAYOUT", "0") => "Off",
        ("KYTY_THREAD_RT", "0") => "Off (recommended)", ("KYTY_THREAD_RT", "1") => "Opt-in real-time (FIFO/RR)",
        ("KYTY_AMM_VA_BATCH", "1") => "Enabled (default)", ("KYTY_AMM_VA_BATCH", "0") => "Disabled",
        ("KYTY_AMM_U1", "0") => "Off (default)", ("KYTY_AMM_U1", "1") => "Enabled (U1 batching)",
        ("KYTY_AMM_DEMOTE", "1") => "Enabled (default)", ("KYTY_AMM_DEMOTE", "0") => "Disabled",
        ("KYTY_AMM_RESIDENT_PACK", "1") => "Enabled (default)", ("KYTY_AMM_RESIDENT_PACK", "0") => "Disabled",
        ("KYTY_NATIVE_GPU_KEPT_REMAP", "auto") => "Auto (kernel-detected)", ("KYTY_NATIVE_GPU_KEPT_REMAP", "1") => "Force on", ("KYTY_NATIVE_GPU_KEPT_REMAP", "0") => "Force off",
        ("KYTY_FLIP_RATE", "auto") => "Game default", ("KYTY_FLIP_RATE", "0") => "Every vblank",
        ("KYTY_FLIP_RATE", "1") => "Every 2 vblanks", ("KYTY_FLIP_RATE", "2") => "Every 3 vblanks",
        ("KYTY_VBLANK_LEAD_MS", "0") => "Off (default)", ("KYTY_VBLANK_LEAD_MS", "1") => "1 ms", ("KYTY_VBLANK_LEAD_MS", "2") => "2 ms", ("KYTY_VBLANK_LEAD_MS", "4") => "4 ms", ("KYTY_VBLANK_LEAD_MS", "6") => "6 ms (Superkeka preset)", ("KYTY_VBLANK_LEAD_MS", "8") => "8 ms",
        ("KYTY_NATIVE_GPU_PM4_MODE", "fast") => "Legacy renderer", ("KYTY_NATIVE_GPU_PM4_MODE", "upstream") => "Current renderer",
        ("KYTY_BC250_AUDIO_TEST", "off") => "Original mix", ("KYTY_BC250_AUDIO_TEST", "dialogue") => "Dialogue test",
        ("language", "0") => "Japanese", ("language", "1") => "English (US)", ("language", "2") => "French",
        ("language", "3") => "Spanish", ("language", "4") => "German", ("language", "5") => "Italian",
        _ => KytyBridge.Options.FirstOrDefault(o => o.Id == id)?.Boolean == true ? (value == "1" ? "On" : "Off") : string.IsNullOrEmpty(value) ? "Not set" : value,
    };

    private static string Describe(string id) => id switch
    {
        "upscaler" => "Automatic: HLX / FSR 4 replaces the game's upscaler once Kyty has verified its inputs (games whose interface was identified); other games keep theirs. Or force the game's reconstruction or an HLX path. Choose it here: switching upscalers during play can crash the system on the BC-250 when memory is tight.",
        "framegen" => "FSR 3.1 adds a generated frame between real frames using the game's depth and motion. Automatic enables it below 50 real FPS. It pauses when shared memory is low. Switch in game: PS button > Upscaling.",
        "upscale_preset" => "Sets internal render resolution relative to your chosen Output resolution (e.g. 4K Performance = 1920×1080 → 3840×2160; 1440p Performance = 1280×720 → 2560×1440). Changes apply on the next launch.",
        "upscale_output" => "Target output resolution that the upscaler reconstructs to. Render presets scale automatically from this resolution (or Display / window resolution when set to Use display resolution).",
        "archive_reader" => "The parallel reader coalesces compressed blocks. Both readers accept Zstd and KYL4 on the consolidated backend.",
        "zswap_shrinker" => "Per-game host zswap shrinker policy (/sys/module/zswap/parameters/shrinker_enabled, global while playing, restored on exit/crash). Auto enables for Ghost of Yotei (PPSA26344) and Demon's Souls (PPSA01341), disables for GTA VI (PPSA38500), and leaves other titles unchanged. Requires opt-in AppRun --install-zswap-helper.",
        "KYTY_THREAD_LAYOUT" => "Controls PS5 CPU core partitioning on 16-CPU hosts (guest on CPUs 0-12, Kyty host threads on CPUs 13-15). Automatically falls back on hosts without CPUs 0-15.",
        "KYTY_THREAD_RT" => "Opt-in real-time FIFO/RR priorities for guest threads. Off by default to avoid starving kernel softirqs/workers; enable only when comparing MastaG RT scheduling.",
        "KYTY_AMM_VA_BATCH" => "Coalesces up to 64 consecutive AMM map records under one fail-closed deferred DRM timeline syncobj wait (off when U1 is enabled).",
        "KYTY_AMM_U1" => "Alternative U1 AMM map-record batching path (mutually exclusive with KYTY_AMM_VA_BATCH).",
        "KYTY_AMM_DEMOTE" => "Reclaims unused 16 MiB automatic (AMM) GTT blocks back to sparse memfd holes under memory pressure.",
        "KYTY_AMM_RESIDENT_PACK" => "Packs AMM allocations into already-resident 16 MiB GTT blocks to reduce physical memory fragmentation.",
        "KYTY_NATIVE_GPU_KEPT_REMAP" => "Auto remaps the kept remainder of split 2 MiB entries on older kernels and skips the extra GEM_VA when amdgpu.bc250_prt_remainder_huge=Y is present.",
        "KYTY_FLIP_RATE" => "Overrides the flip interval requested by the game. This can change game speed in titles that tie simulation to the flip interval.",
        "KYTY_VBLANK_LEAD_MS" => "Opt-in Superkeka display vblank phase lock (DRM CRTC sequence). Keeps the fixed-rate vblank timer ahead of the host display's vblank by the chosen lead in ms (Off by default).",
        "KYTY_NATIVE_GPU_PM4_MODE" => "The legacy renderer preserves the launch route saved by older profiles.",
        "KYTY_NATIVE_GPU_SKIP_PS" => "Demon's Souls only. Checked against the exact installed game version.",
        "KYTY_DEMONS_SCREAM_ASSERT_RECOVERY" => "Selects the separate recovery build for Demon's Souls.",
        "keymap" => "One Control=Input mapping per line.",
        "patch" => "Only a JSON or PS Patch System XML patch matching this game's title ID and version is applied. XML choices are saved in-game for the next launch.",
        "volume" => "DualSense built-in speaker level.", "vibration" => "DualSense vibration strength.",
        "fg_mode" => "Fixed doubles presentation FPS. Adaptive targets 60 FPS. Requires your Steam copy of Lossless Scaling and takes precedence over native frame generation.",
        _ => "",
    };
}
