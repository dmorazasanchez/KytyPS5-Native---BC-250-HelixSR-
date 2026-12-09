using System.Diagnostics;
using Avalonia;
using Avalonia.Animation;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Interactivity;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Threading;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private readonly List<Button> _tributeActions = [];
    private ScrollViewer? _odeScroll;
    private Action? _tributeBack;
    private static readonly FontFamily OdeTypeface = new("avares://KytyPS5/Assets/Fonts#Liberation Serif");

    private static (string Accent, string Panel, string Art) TributeTheme(string id) => id switch
    {
        "superkeka" => ("#E7CC93", "#121E35",
            "M12 82 H212 M28 75 H196 M42 68 H182 M54 64 V38 M68 64 V38 M99 64 V38 M125 64 V38 M156 64 V38 M170 64 V38 M46 34 H178 L112 7 Z M69 29 H155 M14 19 H29 M21 12 V26 M189 14 H208 M198 5 V23"),
        "mastag" => ("#F2B774", "#281C1C",
            "M18 28 H57 L75 46 H112 M17 67 H61 L78 54 H112 M206 28 H169 L151 46 H112 M207 67 H165 L148 54 H112 M24 48 H64 M160 48 H200 M87 31 H137 V69 H87 Z M102 41 H122 V59 H102 Z M112 15 C128 29 107 34 114 44 C95 37 102 26 112 15 Z M44 10 H70 L84 23 M180 88 H152 L138 76"),
        _ => ("#D5C9FA", "#211B35",
            "M14 78 C63 78 75 13 112 13 C148 13 163 78 210 78 M14 63 C64 63 75 30 112 30 C149 30 160 63 210 63 M14 48 C63 48 78 47 112 47 C146 47 162 48 210 48 M14 33 C64 33 75 64 112 64 C149 64 160 33 210 33 M14 18 C63 18 75 81 112 81 C148 81 163 18 210 18 M191 5 C177 14 185 29 199 25 C184 36 172 15 191 5 Z"),
    };

    private static Control TributeArt(string id)
    {
        var theme = TributeTheme(id);
        return new Viewbox
        {
            Width = 224, Height = 96, Stretch = Stretch.Uniform,
            Child = new Avalonia.Controls.Shapes.Path
            {
                Data = Geometry.Parse(theme.Art), Stroke = Brush(theme.Accent), StrokeThickness = 1.6,
                Width = 224, Height = 96,
            },
        };
    }

    private void ShowTributes(string? focusId = null, bool fromSettings = false)
    {
        _page = "tributes"; _backdrop.Opacity = .07;
        _odeScroll = null;
        _tributeActions.Clear();
        _tributeBack = fromSettings ? () => ReturnToSetting("Tributes") : () => OpenPage("home");
        SetActiveTab(3);
        var page = new StackPanel { Margin = new(70, 32, 70, 24), Spacing = 16 };
        page.Children.Add(Text("To Those Who Made the Impossible Possible", 46, weight: FontWeight.Light));
        var subtitle = Text("Three minds, three crafts, one extraordinary achievement.", 24, "#C6CCD9");
        subtitle.FontStyle = FontStyle.Italic;
        page.Children.Add(subtitle);
        var cards = new Grid { Margin = new(0, 27, 0, 10), ColumnSpacing = 24 };
        page.Children.Add(cards);
        foreach (var contributor in Tributes.LoadContributors(Tributes.DirectoryPath))
        {
            var theme = TributeTheme(contributor.Id);
            var button = Button("Read tribute", () => ShowOde(contributor.Id, () => ShowTributes(contributor.Id, fromSettings)), "tribute");
            button.Padding = new(25);
            button.Background = Brush(theme.Panel);
            button.Tag = contributor.Id;
            var inner = new Grid { RowDefinitions = new("120,52,68,46"), RowSpacing = 6 };
            inner.Children.Add(TributeArt(contributor.Id));
            var name = Text(contributor.Name, 32, weight: FontWeight.SemiBold);
            Grid.SetRow(name, 1); inner.Children.Add(name);
            var title = Text(contributor.Title, 23, theme.Accent);
            title.FontFamily = OdeTypeface;
            Grid.SetRow(title, 2); inner.Children.Add(title);
            var action = Text("Read tribute  →", 19, "#DFE7F5");
            Grid.SetRow(action, 3); inner.Children.Add(action);
            button.Content = inner;
            Avalonia.Automation.AutomationProperties.SetName(button, $"{contributor.Name}  ·  {contributor.Title}");
            Grid.SetColumn(button, cards.ColumnDefinitions.Count);
            cards.ColumnDefinitions.Add(new ColumnDefinition(1, GridUnitType.Star));
            cards.Children.Add(button);
            _tributeActions.Add(button);
        }
        if (_tributeActions.Count == 0) page.Children.Add(Note("The contributor manifest could not be loaded."));
        var credits = Button("Software credits & licenses", ShowSoftwareCredits, "nav");
        credits.FontSize = 17;
        credits.HorizontalAlignment = HorizontalAlignment.Left;
        _tributeActions.Add(credits);
        page.Children.Add(credits);
        SetTributeBody(new ScrollViewer { Content = page, HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled });
        Focus(_tributeActions.FirstOrDefault(b => (string?)b.Tag == focusId && focusId is not null) ?? _tributeActions[0]);
        UpdateHints();
    }

    private void ShowOde(string id, Action back)
    {
        var contributor = Tributes.LoadContributors(Tributes.DirectoryPath).FirstOrDefault(c => c.Id == id);
        if (contributor is null)
        {
            Message("Tribute unavailable", "The contributor’s entry could not be read from the local manifest.");
            return;
        }
        var theme = TributeTheme(id);
        var blocks = Tributes.LoadOde(Tributes.DirectoryPath, contributor);
        var content = new StackPanel { Spacing = 22, Margin = new(0, 14, 28, 26) };
        if (blocks is not { Count: > 0 }) content.Children.Add(Note("The local ode file is unavailable."));
        else
        {
            foreach (var block in blocks)
            {
                var poem = Text(block.Text, block.Heading == 0 ? 31 : block.Heading == 1 ? 35 : 28,
                    block.Heading == 0 ? "#F3F0EA" : theme.Accent);
                poem.FontFamily = OdeTypeface;
                poem.LineHeight = block.Heading == 0 ? 40 : double.NaN;
                content.Children.Add(poem);
            }
        }

        var about = new StackPanel { Spacing = 16, Margin = new(27, 16, 5, 0) };
        about.Children.Add(TributeArt(id));
        about.Children.Add(Text(contributor.Description ?? "", 20, "#CAD4E4"));

        var title = new StackPanel { Spacing = 0 };
        title.Children.Add(Text(contributor.Name, 36, weight: FontWeight.SemiBold));
        var epithet = Text(contributor.Title, 29, theme.Accent); epithet.FontFamily = OdeTypeface;
        title.Children.Add(epithet);
        var page = new Grid { Margin = new(70, 12, 70, 0), RowDefinitions = new("105,*,69"), ColumnDefinitions = new("*,340"), ColumnSpacing = 40 };
        Grid.SetColumnSpan(title, 2); page.Children.Add(title);
        _odeScroll = new ScrollViewer
        {
            Content = content, HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
        };
        Grid.SetRow(_odeScroll, 1); page.Children.Add(_odeScroll);
        Grid.SetRow(about, 1); Grid.SetColumn(about, 1); page.Children.Add(about);

        _page = "ode"; _backdrop.Opacity = .07; _tributeBack = back;
        _tributeActions.Clear();
        var actions = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 14 };
        var backButton = Button("←  Back", back, "nav");
        actions.Children.Add(backButton); _tributeActions.Add(backButton);
        if (Uri.TryCreate(contributor.Repository, UriKind.Absolute, out var uri) && uri.Scheme == "https")
        {
            var repository = Button("Project repository  ↗", () => OpenCreditLink(uri), "nav");
            actions.Children.Add(repository); _tributeActions.Add(repository);
        }
        Grid.SetRow(actions, 2); Grid.SetColumnSpan(actions, 2); page.Children.Add(actions);
        SetActiveTab(3);
        SetTributeBody(page);
        Focus(backButton);
        UpdateHints();
    }

    private void SetTributeBody(Control page)
    {
        var panel = new Border
        {
            Child = page, Opacity = .86,
            Transitions = new Transitions { new DoubleTransition
                { Property = OpacityProperty, Duration = TimeSpan.FromMilliseconds(130) } },
        };
        _body.Content = panel;
        Dispatcher.UIThread.Post(() => panel.Opacity = 1, DispatcherPriority.Background);
    }

    private void ShowSoftwareCredits()
    {
        var credits = BeginModal("Software credits & licenses",
            "KytyPS5 and the KytyPS5-Native upstream are credited in the formal runtime inventory. " +
            "Copyright notices and license texts ship in the application’s licenses directory.");
        var directory = System.IO.Path.Combine(ImplementationSettings.BundleRoot, "licenses");
        var inventory = new[] { "THIRD-PARTY.md", "README.md" }
            .Select(name => System.IO.Path.Combine(directory, name)).FirstOrDefault(File.Exists);
        if (inventory is not null)
            ModalButtons(credits, ("Formal attribution", () => OpenCreditLink(new Uri(inventory))));
        ModalButtons(credits, ("Licenses directory", () => OpenCreditLink(new Uri(directory))), ("Back", CloseModal));
        Focus(_modalRows[0][0]);
    }

    private void OpenCreditLink(Uri uri)
    {
        try { Process.Start(new ProcessStartInfo(uri.IsFile ? uri.LocalPath : uri.AbsoluteUri) { UseShellExecute = true })?.Dispose(); }
        catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException)
        { Message("Could not open link", e.Message); }
    }

    private void NavigateTributes(PadAction action)
    {
        if (action == PadAction.Back) { _tributeBack?.Invoke(); return; }
        var focused = FocusManager?.GetFocusedElement() as Button;
        var index = _tributeActions.IndexOf(focused!);
        if (NavigateTabs(action, _tributeActions.FirstOrDefault())) return;
        if (_page == "ode" && action is PadAction.Up or PadAction.Down && _odeScroll is { } scroll)
        {
            var step = Math.Max(42, scroll.Viewport.Height * .42);
            scroll.Offset = new Vector(0, Math.Clamp(scroll.Offset.Y + (action == PadAction.Down ? step : -step), 0,
                Math.Max(0, scroll.Extent.Height - scroll.Viewport.Height)));
        }
        else if (_page == "tributes" && action is PadAction.Up or PadAction.Down)
        {
            if (action == PadAction.Down) Focus(_tributeActions[^1]);
            else Focus(index == _tributeActions.Count - 1 ? _tributeActions[0] : _tabs[3]);
        }
        else if (action is PadAction.Left or PadAction.Right)
            Focus(_tributeActions[Math.Clamp(index + (action == PadAction.Right ? 1 : -1), 0, _tributeActions.Count - 1)]);
        else if (action is PadAction.Previous or PadAction.Next)
        {
            if (_page == "ode") _tributeBack?.Invoke();
            else if (action == PadAction.Previous) OpenPage("settings");
        }
        else if (action == PadAction.Accept) focused?.RaiseEvent(new RoutedEventArgs(Avalonia.Controls.Button.ClickEvent));
    }
}
