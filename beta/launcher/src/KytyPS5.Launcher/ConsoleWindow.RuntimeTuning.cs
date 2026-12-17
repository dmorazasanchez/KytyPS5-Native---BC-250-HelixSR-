using Avalonia;
using Avalonia.Automation;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Interactivity;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Threading;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private StackPanel? _runtimeTuningHost;

    private void OnUpscalerProfileChanged(string path) => Dispatcher.UIThread.Post(() =>
    {
        if (!_closing && _page == "settings" && _runtimeTuningHost is { Children.Count: 0 } host &&
            _settingsGame is { } game && game.Path == path)
            AddRuntimeTuning(host, game);
    });

    private void AddRuntimeTuning(StackPanel host, Game? game)
    {
        if (game is not null && !GameRuntimeTuning.SupportsExecutable(game, UpscalerProfiles.Get(game.Path)?.Profile,
                Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT")))
            return;

        var refresh = new List<Action>();

        Button TuningRow(string title, string value, string description = "")
        {
            var row = Setting(title, value, description);
            row.GotFocus += (_, _) => Dispatcher.UIThread.Post(() =>
            {
                if (!row.IsFocused || _settingsContent.Content is not ScrollViewer { Content: Control content } scroll ||
                    row.TranslatePoint(default, content) is not { } position)
                    return;
                var top = scroll.Offset.Y;
                var offset = position.Y < top ? position.Y : Math.Max(top, position.Y + row.Bounds.Height - scroll.Viewport.Height);
                if (offset != top) scroll.Offset = new Vector(scroll.Offset.X, offset);
            }, DispatcherPriority.Loaded);
            return row;
        }

        bool Save(Action<Dictionary<string, string>> update)
        {
            try
            {
                KytyBridge.UpdateProfile(game?.TitleId, game?.Path, update, clearMenuPreferences: false);
                update(_values);
                _saveStatus.Text = "✓  Saved  /  Game restart required";
                return true;
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException or System.Text.Json.JsonException)
            {
                Message("Could not save setting", e.Message);
                return false;
            }
        }

        void AddOption(StackPanel panel, GameRuntimeTuning.Option option)
        {
            int Index() => Array.IndexOf(option.Values, GameRuntimeTuning.Value(option, _values));
            var row = TuningRow(option.Label, option.Labels[Index()], option.Description);
            void Refresh() => UpdateRowValue(row, option.Labels[Index()]);
            void Adjust(int direction)
            {
                var next = (Index() + direction + option.Values.Length) % option.Values.Length;
                if (Save(values => values[option.Id] = option.Values[next])) Refresh();
            }
            refresh.Add(Refresh);
            _adjust[row] = Adjust;
            row.Click += (_, _) => Adjust(1);
            panel.Children.Add(row);
        }

        void AddStrength(StackPanel panel)
        {
            const double step = 0.1;
            const string label = "Local correction strength";
            double Read() => GameRuntimeTuning.LocalStrength(_values);
            var row = TuningRow(label, "");
            var grid = new Grid { RowDefinitions = new("Auto,Auto"), ColumnDefinitions = new("*,Auto"), RowSpacing = 6, ColumnSpacing = 16 };
            grid.Children.Add(Text(label, 22));
            var value = Text(GameRuntimeTuning.FormatStrength(Read()), 21, "#BBDFFF");
            Grid.SetColumn(value, 1);
            grid.Children.Add(value);
            var slider = new Slider
            {
                Minimum = 0, Maximum = 1, Value = Read(), SmallChange = step, LargeChange = step,
                TickFrequency = step, IsSnapToTickEnabled = true, Focusable = false,
                HorizontalAlignment = HorizontalAlignment.Stretch,
            };
            AutomationProperties.SetName(slider, label);
            slider.AddHandler(InputElement.PointerPressedEvent, (_, _) => Focus(row), RoutingStrategies.Tunnel, handledEventsToo: true);
            Grid.SetRow(slider, 1);
            Grid.SetColumnSpan(slider, 2);
            grid.Children.Add(slider);
            row.Content = grid;

            void Refresh()
            {
                slider.Value = Read();
                value.Text = GameRuntimeTuning.FormatStrength(slider.Value);
            }
            refresh.Add(Refresh);
            slider.ValueChanged += (_, _) =>
            {
                var next = Math.Round(slider.Value, 1);
                if (next == Read()) return;
                Save(values => values[GameRuntimeTuning.Strength] = GameRuntimeTuning.FormatStrength(next));
                Refresh();
            };
            _adjust[row] = direction => slider.Value = Math.Clamp(Read() + direction * step, 0, 1);
            row.Click += (_, _) => _adjust[row](1);
            panel.Children.Add(row);
        }

        void AddSection(string title, string description, Action<StackPanel> build)
        {
            var header = TuningRow(title, "Show", description);
            AutomationProperties.SetName(header, title);
            host.Children.Add(header);
            var panel = new StackPanel { Spacing = 10, IsVisible = false };
            var start = _rows.Count;
            build(panel);
            var sectionRows = _rows.GetRange(start, _rows.Count - start);
            _rows.RemoveRange(start, sectionRows.Count);
            host.Children.Add(panel);
            header.Click += (_, _) =>
            {
                panel.IsVisible = !panel.IsVisible;
                var index = _rows.IndexOf(header) + 1;
                if (panel.IsVisible) _rows.InsertRange(index, sectionRows);
                else _rows.RemoveRange(index, sectionRows.Count);
                UpdateRowValue(header, panel.IsVisible ? "Hide" : "Show");
            };
        }

        host.Children.Add(Note(game is null
            ? "Global correction defaults for verified PPSA38500 executables. A game profile can override these choices."
            : "These settings apply with the tested PPSA38500 backend. Restart the game to apply changes."));
        AddSection("Frame generation corrections", "Tune the corrections used with Helix and native FSR 3.1 frame generation.", panel =>
        {
            foreach (var option in GameRuntimeTuning.Corrections)
            {
                AddOption(panel, option);
                if (option.Id == GameRuntimeTuning.Local) AddStrength(panel);
            }
        });
        var reset = TuningRow("Restore Defaults", "Restore", "Restore this game’s frame generation correction defaults.");
        reset.Click += (_, _) =>
        {
            if (!Save(GameRuntimeTuning.RestoreCorrections)) return;
            _values = KytyBridge.Load(game?.TitleId, game?.Path);
            foreach (var update in refresh) update();
            _saveStatus.Text = "✓  Defaults restored  /  Game restart required";
        };
        host.Children.Add(reset);
    }
}
