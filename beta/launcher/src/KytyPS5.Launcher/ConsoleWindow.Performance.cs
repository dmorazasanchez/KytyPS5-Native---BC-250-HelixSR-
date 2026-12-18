using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using Avalonia.Media;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private string? _profileInspection;
    private string _superkekaVariant = "main";
    private readonly Dictionary<Button, (int Card, int Action)> _profileGridActions = [];
    private static readonly string[] ComparisonProfiles =
        [ImplementationSettings.Consolidated, "mastag", "superkeka-main", "superkeka-dev", "compatibility"];

    private void RefreshSettingsFocus(string? name = null)
    {
        SetCategory(_category);
        Focus(_rows.FirstOrDefault(b => name is not null && b.Name == name) ?? _rows.FirstOrDefault() ?? _categories[_category]);
    }

    private Button ActionRow(StackPanel parent, string title, string state, string description, Action action, string? name = null)
    {
        var row = Setting(title, state, description);
        if (name is not null) row.Name = name;
        row.Click += (_, _) => action();
        parent.Children.Add(row);
        return row;
    }

    private bool UpdatePerformance(Action<Dictionary<string, string>> update)
    {
        try
        {
            KytyBridge.UpdateProfile(_settingsGame?.TitleId, _settingsGame?.Path, update, clearMenuPreferences: false);
            _values = KytyBridge.Load(_settingsGame?.TitleId, _settingsGame?.Path);
            _saveStatus.Text = "✓  Saved  /  Applies on the next launch";
            return true;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or System.Text.Json.JsonException)
        {
            Message("Could not save setting", e.Message);
            return false;
        }
    }

    private void AddPerformanceProfiles(StackPanel content)
    {
        if (_profileInspection is { } inspection) { AddProfileInspection(content, inspection); return; }
        var active = ImplementationSettings.Base(_values);

        var backend = _values.GetValueOrDefault(ImplementationSettings.Backend, ImplementationSettings.Consolidated);
        var customized = ImplementationSettings.HasOverrides(_values);
        content.Children.Add(Text("Active  ·  " + ImplementationSettings.ProfileName(active) +
            (customized ? "  ·  Custom overrides active" : ""), 20, "#BBDFFF", FontWeight.SemiBold));
        if (backend != ImplementationSettings.Consolidated || _values.GetValueOrDefault(ImplementationSettings.LegacyRenderer) == "fast")
            content.Children.Add(Note("A developer backend is selected. Profile availability follows that executable."));

        var cards = new Grid { ColumnDefinitions = new("*,*,*"), ColumnSpacing = 14 };
        content.Children.Add(cards);
        Card(0, "dmoraza", "Dmorazasanchez", "Recommended", "#9FCFFF", "#142C45",
            "The validated Beta 15/16 configuration.", "Helix, graphics, frame generation, KYL4 and native GPU memory.");
        Card(1, "mastag", "MastaG", "", "#F2B774", "#2B221E",
            "BC-250 memory and streaming strategies.", "Contiguous AMM allocation, batching, stream renewal and measured APR tuning.",
            "The Smith of Silicon");
        Card(2, "superkeka-" + _superkekaVariant, "Superkeka", "", "#E7CC93", "#1C2739",
            "Native emulator allocation strategies.", "Main uses first fit. Dev uses block-aware best fit.", "The Architect of Worlds");

        ActionRow(content, "Compatibility", active == "compatibility" ? "Active" : "Apply profile",
            "Conservative unbind, virtual memory and APR settings.", () => ApplyProfile("compatibility", "CompatibilityProfile"), "CompatibilityProfile");
        ActionRow(content, "Custom", active == "custom" ? "Active" : "Apply profile",
            "Use the consolidated defaults as a starting point for your own strategies.", () => ApplyProfile("custom", "CustomProfile"), "CustomProfile");
        ActionRow(content, "Compare profiles", "View differences", "Compare allocation, synchronization and streaming settings.",
            () => Inspect("compare"), "CompareProfiles");
        ActionRow(content, "Restore profile defaults", "Restore", "Clear effective strategy overrides in this scope.", () =>
            Confirm("Restore profile defaults?", "This scope will use the selected base profile’s settings.",
                "Restore defaults", () =>
                {
                    if (UpdatePerformance(values =>
                    {
                        ImplementationSettings.ClearOverrides(values);
                        if (_settingsGame is not null) values[ImplementationSettings.DefaultsOnly] = "1";
                    })) RefreshSettingsFocus("RestorePerformance");
                }), "RestorePerformance");
        if (_settingsGame is not null)
            ActionRow(content, "Inherit global performance settings", "Use global",
                "Clear this game's base profile and strategy overrides.", () =>
                {
                    if (UpdatePerformance(values =>
                    {
                        values.Remove(ImplementationSettings.Preset);
                        values.Remove(ImplementationSettings.DefaultsOnly);
                        ImplementationSettings.ClearOverrides(values);
                    })) RefreshSettingsFocus("InheritPerformance");
                }, "InheritPerformance");

        // Per-game (or global default) zswap shrinker control + live host/helper status.
        content.Children.Add(Text("Host memory & zswap shrinker", 24, "#C6DFFF", FontWeight.SemiBold));
        var zswapVal = ZswapShrinker.Normalize(_values.GetValueOrDefault(ZswapShrinker.OptionId, "auto"));
        var zswapStatus = ZswapShrinker.ProbeStatus(zswapVal, _settingsGame?.TitleId);
        var (statusBadge, statusDetail) = ZswapShrinker.FormatUiStatus(zswapVal, _settingsGame?.TitleId, zswapStatus);
        var zswapRow = Setting("Zswap shrinker", ZswapShrinker.ChoiceLabel(zswapVal), Describe(ZswapShrinker.OptionId));
        zswapRow.Name = "ZswapShrinkerSetting";
        void AdjustZswap(int direction)
        {
            using var operation = _audio.Sounds.Operation();
            var current = ZswapShrinker.Normalize(_values.GetValueOrDefault(ZswapShrinker.OptionId, "auto"));
            var idx = Array.IndexOf(ZswapShrinker.Choices, current);
            var next = ZswapShrinker.Choices[(Math.Max(0, idx) + direction + ZswapShrinker.Choices.Length) % ZswapShrinker.Choices.Length];
            if (!SaveValue(ZswapShrinker.OptionId, next)) return;
            _audio.Sounds.Request(next == "enabled" ? UiSound.Enable : next == "disabled" ? UiSound.Disable : UiSound.Confirm);
            RefreshSettingsFocus("ZswapShrinkerSetting");
        }
        _adjust[zswapRow] = AdjustZswap;
        zswapRow.Click += (_, _) => AdjustZswap(1);
        content.Children.Add(zswapRow);
        AddReadOnlyRow(content, "Zswap shrinker status", statusBadge, statusDetail);

        void Card(int column, string id, string name, string badge, string accent, string panel,
            string description, string strengths, string? tribute = null)
        {
            var isSuperkeka = column == 2;
            var selected = isSuperkeka ? active.StartsWith("superkeka-", StringComparison.Ordinal) : active == id;
            var inner = new Grid { RowDefinitions = new("37,32,*,44,46,46,46"), RowSpacing = 6, MinHeight = 370 };
            inner.Children.Add(Text(name, 25, weight: FontWeight.SemiBold));
            var state = selected ? "Active" + (isSuperkeka ? "  ·  " + (active.EndsWith("dev") ? "Dev" : "Main") : "") : "";
            var secondary = Text(string.Join("  ·  ", new[] { badge, state }.Where(s => s.Length > 0)), 15, accent, FontWeight.SemiBold);
            Grid.SetRow(secondary, 1); inner.Children.Add(secondary);
            var info = new StackPanel { Spacing = 7 };
            info.Children.Add(Text(description, 18));
            info.Children.Add(Text(strengths, 17, "#BECCDD")); Grid.SetRow(info, 2); inner.Children.Add(info);
            var variant = _superkekaVariant;
            Button? apply = null;
            if (isSuperkeka)
            {
                var choice = CardButton("Variant  ·  " + (variant == "dev" ? "Dev" : "Main"), 3, () => { });
                choice.Click += (_, _) => SwitchVariant();
                _adjust[choice] = _ => SwitchVariant();
                void SwitchVariant()
                {
                    variant = variant == "dev" ? "main" : "dev";
                    _superkekaVariant = variant;
                    choice.Content = "Variant  ·  " + (variant == "dev" ? "Dev" : "Main");
                    if (apply is not null) apply.Content = (active == "superkeka-" + variant ? "Reapply " : "Apply ") + (variant == "dev" ? "Dev" : "Main");
                }
            }
            var applyName = "ApplyProfile" + column;
            apply = CardButton(isSuperkeka ? (active == id ? "Reapply " : "Apply ") + (variant == "dev" ? "Dev" : "Main")
                : selected ? "Reapply profile" : "Apply profile", 4,
                () => ApplyProfile(isSuperkeka ? "superkeka-" + variant : id, applyName), applyName);
            CardButton("Inspect configuration", 5, () => Inspect(isSuperkeka ? "superkeka-" + variant : id), "InspectProfile" + column);
            if (tribute is not null)
            {
                var tributeId = isSuperkeka ? "superkeka" : id;
                CardButton(tribute + "  ↗", 6, () => ShowOde(tributeId, () => ReturnToSetting("Performance", "ProfileTribute" + column)),
                    "ProfileTribute" + column);
            }
            var card = new Border
            {
                Background = Brush(panel), BorderBrush = Brush(selected ? accent : "#34445D"), BorderThickness = new(selected ? 2 : 1),
                CornerRadius = new(13), Padding = new(16, 13), Child = inner,
            };
            Grid.SetColumn(card, column); cards.Children.Add(card);

            Button CardButton(string label, int row, Action action, string? controlName = null)
            {
                var button = Button(label, action, "profile");
                button.FontSize = 15; button.Padding = new(9, 3); button.MinHeight = 42;
                if (controlName is not null) button.Name = controlName;
                button.HorizontalContentAlignment = HorizontalAlignment.Center;
                Grid.SetRow(button, row);
                inner.Children.Add(button);
                _rows.Add(button);
                _profileGridActions.Add(button, (column, row));
                return button;
            }
        }

        void ApplyProfile(string id, string focus)
        {
            if (UpdatePerformance(values => values[ImplementationSettings.Preset] = id)) RefreshSettingsFocus(focus);
        }

        void Inspect(string id) { _profileInspection = id; RefreshSettingsFocus(); }
    }

    private bool NavigateProfileGrid(Button focused, PadAction action)
    {
        if (!_profileGridActions.TryGetValue(focused, out var current)) return false;
        if (action is PadAction.Left or PadAction.Right)
        {
            var nextCard = current.Card + (action == PadAction.Right ? 1 : -1);
            var target = _profileGridActions.Where(p => p.Value.Card == nextCard)
                .OrderBy(p => Math.Abs(p.Value.Action - current.Action)).Select(p => p.Key).FirstOrDefault();
            if (target is not null) Focus(target);
            else if (action == PadAction.Left) Focus(_categories[_category]);
            return true;
        }
        if (action is not (PadAction.Up or PadAction.Down)) return false;
        var neighbors = _profileGridActions.Where(p => p.Value.Card == current.Card);
        var next = action == PadAction.Up
            ? neighbors.Where(p => p.Value.Action < current.Action).OrderByDescending(p => p.Value.Action)
            : neighbors.Where(p => p.Value.Action > current.Action).OrderBy(p => p.Value.Action);
        Focus(next.Select(p => p.Key).FirstOrDefault() ??
            (action == PadAction.Up ? _categories[_category] : _rows.FirstOrDefault(b => !_profileGridActions.ContainsKey(b))));
        return true;
    }

    private void AddProfileInspection(StackPanel content, string profile)
    {
        ActionRow(content, profile == "compare" ? "Compare profiles" : ImplementationSettings.ProfileName(profile),
            "Back to profiles", profile == "compare" ? "Settings shared across profiles are omitted." :
            "Profile strategies for the consolidated emulator. The active selection and game overrides are shown separately.",
            () => { _profileInspection = null; RefreshSettingsFocus(profile == "compare" ? "CompareProfiles" : null); });
        var compare = profile == "compare";
        foreach (var flag in ImplementationSettings.Flags.Where(f => !f.Hidden))
        {
            var plans = ComparisonProfiles.Select(id => ImplementationSettings.Plan(flag, id)).ToArray();
            if (compare ? plans.Distinct().Count() == 1 : flag.Baseline is null && ImplementationSettings.Plan(flag, profile) is null)
                continue;
            var legend = compare
                ? string.Join("\n", ComparisonProfiles.Select((id, i) => (id, value: plans[i])).GroupBy(x => x.value)
                    .Select(gr => string.Join(" / ", gr.Select(x => ImplementationSettings.ProfileName(x.id))) + "   " + flag.Display(gr.Key)))
                : "Profile default  " + flag.Display(ImplementationSettings.Plan(flag, profile));
            if (!compare && profile == ImplementationSettings.Base(_values) && _values.TryGetValue(flag.Id, out var choice) && choice != "inherit")
                legend += "\nRequested override  " + flag.Display(choice);
            if (!flag.Backends.Contains(ImplementationSettings.Consolidated))
                legend += "\nReference backend only  ·  " + string.Join(", ", flag.Backends.Select(ImplementationSettings.ProfileName));
            else if (ImplementationSettings.IsTitleMeasured(flag))
                legend += "\nMastaG recommendation measured for PPSA38500";
            AddReadOnlyRow(content, flag.Label, "", legend);
        }
        if (profile != "compare")
            ActionRow(content, "Implementation details", "Open Developer Settings", "See supported values and kernel availability.",
                () => ReturnToSetting("Developer"));
    }

}
