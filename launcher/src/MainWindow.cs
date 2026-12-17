using System.Diagnostics;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Input;
using Avalonia.Layout;
using Avalonia.Media;
using Avalonia.Platform.Storage;
using Avalonia.Threading;
using Avalonia.VisualTree;

namespace RVSelfHost;

public sealed partial class MainWindow : Window
{
    private const string RepoUrl = "https://github.com/techwhipped/rvclient-selfhost";
    private readonly Settings _s = Settings.Load();
    private readonly Connection _c;
    private readonly SystemStats _stats = new();
    private readonly Grid _body = new() { ColumnDefinitions = new ColumnDefinitions("240,*") };
    private readonly Border _side = new() { Background = Ui.Nav, BorderBrush = Ui.Line, BorderThickness = new Thickness(0, 0, 1, 0) };
    private readonly ContentControl _page = new();
    private readonly ScrollViewer _scroll;
    private readonly Border _top = new() { Height = 60, Background = Ui.Nav, BorderBrush = Ui.Line, BorderThickness = new Thickness(0, 0, 0, 1) };
    private readonly StackPanel _toasts = new() { Spacing = 8, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Bottom, Margin = new Thickness(18) };
    private readonly TextBox _search = new() { Watermark = "Search servers, friends, pages...", Width = 300, Height = 36, Background = Ui.Surface2, BorderBrush = Ui.Line, CornerRadius = new CornerRadius(9), Padding = new Thickness(34, 8, 54, 8), FontSize = 13, VerticalContentAlignment = VerticalAlignment.Center };
    private readonly Popup _searchPop = new() { Placement = PlacementMode.Bottom, IsLightDismissEnabled = true };
    private string _current = "play";
    private bool _running, _launching;
    private string _onboardingError = "", _draftName = "";
    private static readonly bool OwnChrome = OperatingSystem.IsWindows();
    private UniformGrid? _sysTiles;

    public MainWindow()
    {
        Title = "rVclient Self-Host";
        Width = 1280; Height = 820; MinWidth = 980; MinHeight = 640;
        Background = Ui.Bg;
        WindowStartupLocation = WindowStartupLocation.CenterScreen;
        if (OwnChrome)
        {
            ExtendClientAreaToDecorationsHint = true;
            ExtendClientAreaChromeHints = Avalonia.Platform.ExtendClientAreaChromeHints.NoChrome;
            ExtendClientAreaTitleBarHeightHint = -1;
        }
        _c = new Connection(_s);
        _c.Changed += () => Dispatcher.UIThread.Post(Render);
        _c.CustomCreated += (code, mode) => Dispatcher.UIThread.Post(() => OnCustomCreated(code, mode));
        _bridge.Result += (code, ok) => Dispatcher.UIThread.Post(() => OnBridgeResult(ok));
        _bridge.Start();
        _c.Notice += m => Dispatcher.UIThread.Post(() => Toast(m));
        _c.HostKeyChanged += key => _bridge.SetHostKey(key);   // console access on/off for the running game, without a restart

        _scroll = new ScrollViewer { Content = new Border { Padding = new Thickness(30, 24, 30, 30), Child = _page } };
        Grid.SetColumn(_scroll, 1);
        _body.Children.Add(_side);
        _body.Children.Add(_scroll);
        var root = new DockPanel();
        DockPanel.SetDock(_top, Dock.Top);
        root.Children.Add(_top);
        root.Children.Add(_body);
        var layers = new Grid();
        layers.Children.Add(root);
        layers.Children.Add(_toasts);
        Content = layers;

        _search.TextChanged += (_, _) => ShowSearch();
        _search.KeyDown += (_, e) => { if (e.Key == Key.Enter) { RunFirstSearchHit(); e.Handled = true; } else if (e.Key == Key.Escape) _searchPop.IsOpen = false; };
        KeyDown += (_, e) => { if (e.Key == Key.K && e.KeyModifiers.HasFlag(KeyModifiers.Control)) { _search.Focus(); e.Handled = true; } };

        if (_s.GameExe.Length == 0 && Platform.SetupGame() is { Length: > 0 } g) { _s.GameExe = g; _s.Save(); }
        Game.Restore(_s);
        if (_s.HasCommunity) { _c.Start(); _ = RefreshHostInfoAsync(); }
        else if (Program.StartLink.Length == 0) _ = ConnectLocalAsync();
        Render();
        if (Program.StartLink.Length > 0) Dispatcher.UIThread.Post(() => ShowConnect(Program.StartLink));

        DispatcherTimer.Run(() => { if (_c.State == LinkState.SignedIn && (_current == "custom" || _c.Custom is not null)) _ = _c.RefreshCustomAsync(); return true; }, TimeSpan.FromSeconds(5));
        DispatcherTimer.Run(() => { _ = CheckGameAsync(); return true; }, TimeSpan.FromSeconds(2));
        DispatcherTimer.Run(() => { if (_c.State == LinkState.SignedIn) _ = _c.RefreshServersAsync(); return true; }, TimeSpan.FromSeconds(15));
        DispatcherTimer.Run(() =>
        {
            if (!_s.IsHost) return true;
            _ = Task.Run(_stats.Sample).ContinueWith(_ => Dispatcher.UIThread.Post(FillSystemTiles));
            return true;
        }, TimeSpan.FromSeconds(3));
        Closing += (_, _) => { _c.Stop(); Game.Restore(_s); };
    }

    private bool IsTyping => FocusManager?.GetFocusedElement() is TextBox;

    public void OnHandOff(string msg)
    {
        if (WindowState == WindowState.Minimized) WindowState = WindowState.Normal;
        Activate();
        if (msg.StartsWith("connect:", StringComparison.Ordinal)) ShowConnect(msg["connect:".Length..]);
    }

    // The community runs on this PC: ask it again for its admin address (the host's tools).
    private async Task RefreshHostInfoAsync()
    {
        if (!IsLocal(_s.GameApiUrl)) { if (_s.AdminUrl.Length > 0) { _s.AdminUrl = ""; _s.Save(); } return; }
        try
        {
            using var cts = new CancellationTokenSource(2000);
            var info = await Community.FindAsync(_s.GameApiUrl, cts.Token);
            if (info.AdminUrl != _s.AdminUrl) { _s.AdminUrl = info.AdminUrl; _s.Save(); Render(); }
        }
        catch { }
    }

    private static bool IsLocal(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) && (u.IsLoopback || u.Host == "localhost");

    private async Task ConnectLocalAsync()
    {
        var info = await Community.FindLocalAsync();
        if (info is null || _s.HasCommunity) return;
        UseCommunity(info);
        Toast($"Connected to {info.Name}, running on this PC");
    }

    private void UseCommunity(Community.Info info)
    {
        _c.Stop();
        _s.CommunityName = info.Name; _s.LauncherUrl = info.LauncherUrl; _s.GameApiUrl = info.GameApiUrl; _s.AdminUrl = info.AdminUrl; _s.Save();
        Log.Info($"community: {info.Name} ({info.LauncherUrl}, {info.GameApiUrl}){(info.AdminUrl.Length > 0 ? " - hosted on this PC" : "")}");
        _onboardingError = "";
        _current = "play";
        _c.Start();
        Render();
    }

    private async Task CheckGameAsync()
    {
        var running = await Task.Run(() => Game.IsRunning(_s));
        if (running == _running) return;
        _running = running;
        if (running) _launching = false;
        else _ = Task.Run(() => Game.Restore(_s));
        Render();
    }

    // ================================================================ chrome

    private Control TopBar(bool full)
    {
        var bar = new Grid { ColumnDefinitions = new ColumnDefinitions("240,*,Auto,Auto"), Background = Brushes.Transparent };
        var brand = Ui.H(11, Logo(34), Ui.V(0, Ui.T("rVclient Self-Host", 16, null, FontWeight.Bold, false), Ui.T(full ? "Play · Friends · " + (_s.IsHost ? "Host" : "Community") : "Community launcher", 11, Ui.Text3, FontWeight.Normal, false)));
        brand.Margin = new Thickness(20, 0, 0, 0); brand.VerticalAlignment = VerticalAlignment.Center;
        bar.Children.Add(brand);
        if (full)
        {
            var searchBox = new Grid { Margin = new Thickness(24, 0, 0, 0), VerticalAlignment = VerticalAlignment.Center, HorizontalAlignment = HorizontalAlignment.Left };
            if (_search.Parent is Panel p0) p0.Children.Remove(_search);
            searchBox.Children.Add(_search);
            var ic = Icons.Of(Icons.Search, Ui.Text3, 16); ic.Margin = new Thickness(11, 0, 0, 0); ic.HorizontalAlignment = HorizontalAlignment.Left; ic.IsHitTestVisible = false;
            searchBox.Children.Add(ic);
            var kbd = new Border { Background = Ui.Surface3, CornerRadius = new CornerRadius(5), Padding = new Thickness(6, 1), Margin = new Thickness(0, 0, 9, 0), HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Center, IsHitTestVisible = false, Child = Ui.T("Ctrl K", 11, Ui.Text3, FontWeight.Normal, false) };
            searchBox.Children.Add(kbd);
            _searchPop.PlacementTarget = _search;
            if (_searchPop.Parent is Panel old) old.Children.Remove(_searchPop);
            searchBox.Children.Add(_searchPop);
            Grid.SetColumn(searchBox, 1); bar.Children.Add(searchBox);

            var right = Ui.H(10, BellButton(), ProfileButton());
            right.VerticalAlignment = VerticalAlignment.Center; right.Margin = new Thickness(0, 0, 14, 0);
            Grid.SetColumn(right, 2); bar.Children.Add(right);
        }
        if (OwnChrome)
        {
            var wc = Ui.H(0, ChromeButton(Icons.Minimize, () => WindowState = WindowState.Minimized),
                ChromeButton(Icons.Maximize, () => WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized),
                ChromeButton(Icons.Close, Close, true));
            Grid.SetColumn(wc, 3); bar.Children.Add(wc);
            bar.PointerPressed += (_, e) =>
            {
                if (e.Source is Visual v && (v is TextBox || v is Button || v.FindAncestorOfType<Button>() is not null || v.FindAncestorOfType<TextBox>() is not null)) return;
                if (e.ClickCount == 2) WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;
                else if (e.GetCurrentPoint(this).Properties.IsLeftButtonPressed) BeginMoveDrag(e);
            };
        }
        return bar;
    }

    private static Button ChromeButton(string icon, Action act, bool close = false)
    {
        var b = new Button { Content = Icons.Of(icon, Ui.Text2, 14, 1.6), Width = 48, Height = 60, Background = Brushes.Transparent, BorderThickness = new Thickness(0), CornerRadius = new CornerRadius(0), HorizontalContentAlignment = HorizontalAlignment.Center, VerticalContentAlignment = VerticalAlignment.Center };
        b.Click += (_, _) => act();
        if (close) { b.PointerEntered += (_, _) => b.Background = Ui.B("#c42b2b"); b.PointerExited += (_, _) => b.Background = Brushes.Transparent; }
        return b;
    }

    private static Control Logo(double size) => new Border
    {
        Width = size, Height = size, CornerRadius = new CornerRadius(size / 3.6),
        Background = new LinearGradientBrush { StartPoint = new RelativePoint(0, 0, RelativeUnit.Relative), EndPoint = new RelativePoint(1, 1, RelativeUnit.Relative), GradientStops = { new GradientStop(Color.Parse("#b39cff"), 0), new GradientStop(Color.Parse("#6d4fe0"), 1) } },
        Child = new TextBlock { Text = "rV", Foreground = Brushes.White, FontWeight = FontWeight.Black, FontSize = size * 0.4, HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center },
    };

    private static Button IconButton(string icon, int badge = 0, string tip = "")
    {
        var g = new Grid();
        g.Children.Add(Icons.Of(icon, Ui.Text2, 19));
        if (badge > 0) g.Children.Add(new Border { Width = 9, Height = 9, CornerRadius = new CornerRadius(5), Background = Ui.Accent, HorizontalAlignment = HorizontalAlignment.Right, VerticalAlignment = VerticalAlignment.Top, Margin = new Thickness(0, -2, -3, 0) });
        var b = new Button { Content = g, Width = 40, Height = 40, Background = Brushes.Transparent, BorderThickness = new Thickness(0), CornerRadius = new CornerRadius(10), HorizontalContentAlignment = HorizontalAlignment.Center, VerticalContentAlignment = VerticalAlignment.Center };
        if (tip.Length > 0) ToolTip.SetTip(b, tip);
        return b;
    }

    private Button BellButton()
    {
        var count = _c.Requests.Count;
        var b = IconButton(Icons.Bell, count, "Notifications");
        var list = Ui.V(10, Ui.T("Notifications", 15, null, FontWeight.Bold));
        foreach (var r in _c.Requests)
        {
            var yes = Ui.Btn("Accept", true, 30); yes.Click += async (_, _) => await _c.AcceptAsync(r.Id);
            var no = Ui.Btn("Decline", false, 30); no.Click += async (_, _) => await _c.DeclineAsync(r.Id);
            list.Children.Add(Ui.V(6, Ui.T($"{r.Name} wants to be friends", 13, null, FontWeight.Medium), Ui.H(6, yes, no)));
        }
        foreach (var n in _c.News.Take(3)) list.Children.Add(Ui.V(2, Ui.T(n.Title, 13, null, FontWeight.SemiBold), Ui.T(n.Message, 12, Ui.Text3)));
        if (count == 0 && _c.News.Count == 0) list.Children.Add(Ui.T("Nothing new.", 13, Ui.Text3));
        b.Flyout = new Flyout { Content = new Border { Width = 320, Padding = new Thickness(6), Child = list }, Placement = PlacementMode.BottomEdgeAlignedRight };
        return b;
    }

    private Button ProfileButton()
    {
        var name = _c.Name.Length > 0 ? _c.Name : _s.PlayerName;
        var b = new Button { Content = Ui.Avatar(name, 36), Padding = new Thickness(0), Background = Brushes.Transparent, BorderThickness = new Thickness(0), CornerRadius = new CornerRadius(10) };
        var settings = Ui.Btn("Settings"); settings.Click += (_, _) => { b.Flyout?.Hide(); Go("settings"); };
        var change = Ui.Btn("Change community"); change.Click += (_, _) => { b.Flyout?.Hide(); ShowConnect(""); };
        b.Flyout = new Flyout
        {
            Placement = PlacementMode.BottomEdgeAlignedRight,
            Content = new Border { Width = 270, Padding = new Thickness(6), Child = Ui.V(12, Ui.H(10, Ui.Avatar(name, 40), Ui.V(1, Ui.T(name, 15, null, FontWeight.Bold, false), Ui.T(_s.CommunityName, 12, Ui.Text3, FontWeight.Normal, false))), Ui.H(8, settings, change)) },
        };
        return b;
    }

    // ---- search (Ctrl+K): pages, servers, friends
    private List<(string Label, string Kind, Action Go)> SearchHits()
    {
        var q = (_search.Text ?? "").Trim().ToLowerInvariant();
        var all = new List<(string, string, Action)>();
        foreach (var (k, l) in Pages()) all.Add((l, "Page", () => Go(k)));
        foreach (var sv in _c.Servers) all.Add((sv.Name, "Server", () => Go("servers")));
        foreach (var f in _c.Friends) all.Add((f.Name, f.Online ? "Friend · online" : "Friend", () => Go("friends")));
        return q.Length == 0 ? new() : all.Where(h => h.Item1.ToLowerInvariant().Contains(q)).Take(8).ToList();
    }

    private void ShowSearch()
    {
        var hits = SearchHits();
        if (hits.Count == 0) { _searchPop.IsOpen = false; return; }
        var list = Ui.V(2);
        foreach (var h in hits)
        {
            var row = new Button { HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch, Background = Brushes.Transparent, BorderThickness = new Thickness(0), Padding = new Thickness(10, 7), CornerRadius = new CornerRadius(7),
                Content = Ui.Row(Ui.T(h.Label, 13, null, FontWeight.Medium, false), Ui.T(h.Kind, 11, Ui.Text3, FontWeight.Normal, false)) };
            row.Click += (_, _) => { _searchPop.IsOpen = false; _search.Text = ""; h.Go(); };
            list.Children.Add(row);
        }
        _searchPop.Child = new Border { Width = 300, Background = Ui.Surface2, BorderBrush = Ui.Line, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(10), Padding = new Thickness(6), Child = list };
        _searchPop.IsOpen = true;
    }

    private void RunFirstSearchHit()
    {
        var h = SearchHits().FirstOrDefault();
        if (h.Go is null) return;
        _searchPop.IsOpen = false; _search.Text = ""; h.Go();
    }

    private IEnumerable<(string Key, string Label)> Pages()
    {
        yield return ("play", "Play"); yield return ("servers", "Servers"); if (ShowCustom) yield return ("custom", "Custom match"); yield return ("friends", "Friends"); yield return ("library", "Library"); yield return ("settings", "Settings");
        if (_s.IsHost) { yield return ("backend", "Backend"); yield return ("logs", "Logs"); }
    }

    private void Go(string key) { _current = key; _cmPicking = false; _search.Text = ""; Render(); _scroll.Offset = default; }

    // ================================================================ render

    private void Render()
    {
        if (!_s.HasCommunity) { Onboarding(ConnectPage(_onboardingError)); return; }
        if (_c.State == LinkState.NeedsAccount) { Onboarding(AccountPage()); return; }
        if (!Game.Found(_s) && _c.State == LinkState.SignedIn) { Onboarding(GamePage()); return; }
        if ((IsTyping || _cmPicking && _current == "custom") && _side.IsVisible && _page.Content is not null) { _side.Child = SidePanel(); return; }   // don't redraw under someone typing
        _top.Child = TopBar(true);
        _side.IsVisible = true;
        Grid.SetColumn(_scroll, 1); Grid.SetColumnSpan(_scroll, 1);
        _side.Child = SidePanel();
        _sysTiles = null;   // the Play page sets it again
        _page.Content = _current switch
        {
            "servers" => ServersPage(), "custom" when ShowCustom => CustomPage(), "friends" => FriendsPage(), "library" => LibraryPage(), "settings" => SettingsPage(),
            "backend" when _s.IsHost => BackendPage(), "logs" when _s.IsHost => LogsPage(), _ => PlayPage(),
        };
    }

    private void Onboarding(Control page)
    {
        _top.Child = TopBar(false);
        _side.IsVisible = false;
        Grid.SetColumn(_scroll, 0); Grid.SetColumnSpan(_scroll, 2);
        var hero = new Border { Height = 200, CornerRadius = new CornerRadius(16), ClipToBounds = true, Child = Art.Skyline(), Margin = new Thickness(0, 0, 0, -70) };
        page.Margin = new Thickness(18, 0);
        _page.Content = new Border { MaxWidth = 600, Margin = new Thickness(0, 10, 0, 0), HorizontalAlignment = HorizontalAlignment.Center, Child = Ui.V(0, hero, page) };
    }

    private Control SidePanel()
    {
        var nav = new StackPanel { Spacing = 3 };
        void Item(StackPanel p, string key, string label, string icon, int badge = 0)
        {
            var on = _current == key;
            var g = new Grid { ColumnDefinitions = new ColumnDefinitions("30,*,Auto") };
            g.Children.Add(Icons.Of(icon, on ? Brushes.White : Ui.Text2, 19));
            var l = Ui.T(label, 14.5, on ? Brushes.White : Ui.Text2, on ? FontWeight.SemiBold : FontWeight.Medium, false); l.VerticalAlignment = VerticalAlignment.Center; Grid.SetColumn(l, 1); g.Children.Add(l);
            if (badge > 0) { var bd = new Border { Background = on ? Ui.B("#ffffff33") : Ui.AccentSoft, CornerRadius = new CornerRadius(999), Padding = new Thickness(7, 1), Child = Ui.T(badge.ToString(), 11, on ? Brushes.White : Ui.AccentText, FontWeight.Bold, false) }; Grid.SetColumn(bd, 2); g.Children.Add(bd); }
            var b = new Button
            {
                Content = g, HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch, Padding = new Thickness(14, 11), CornerRadius = new CornerRadius(12), BorderThickness = new Thickness(0),
                Background = on ? Ui.Accent2 : Brushes.Transparent,
            };
            b.Click += (_, _) => Go(key);
            p.Children.Add(b);
        }
        Item(nav, "play", "Play", Icons.Play);
        Item(nav, "servers", "Servers", Icons.Server);
        if (ShowCustom) Item(nav, "custom", "Custom match", Icons.Star, _c.Custom?.Mine is not null ? 1 : 0);
        Item(nav, "friends", "Friends", Icons.Users, _c.Requests.Count);
        Item(nav, "library", "Library", Icons.Library);
        Item(nav, "settings", "Settings", Icons.Gear);
        var stack = Ui.V(6, nav);
        if (_s.IsHost)
        {
            var manage = new StackPanel { Spacing = 3 };
            Item(manage, "backend", "Backend", Icons.Terminal);
            Item(manage, "logs", "Logs", Icons.List);
            var hdr = Ui.T("MANAGE", 11, Ui.Text3, FontWeight.SemiBold, false); hdr.Margin = new Thickness(14, 16, 0, 4);
            stack.Children.Add(hdr);
            stack.Children.Add(manage);
        }
        var links = Ui.V(2, LinkRow(Icons.Book, "Setup guide", RepoUrl + "/blob/main/SELF-HOSTING.md"), LinkRow(Icons.Code, "Source code", RepoUrl), LinkRow(Icons.Chat, "Give feedback", RepoUrl + "/issues"));
        links.Margin = new Thickness(0, 14, 0, 0);
        stack.Children.Add(Ui.Divider());
        stack.Children.Add(links);

        var (dot, status) = _c.State switch { LinkState.SignedIn => (Ui.Good, "Online"), LinkState.Connecting => (Ui.Warn, "Connecting..."), _ => (Ui.Crit, "Offline") };
        var name = _c.Name.Length > 0 ? _c.Name : _s.PlayerName;
        var account = Ui.Card(Ui.H(11, Ui.Avatar(name, 38), Ui.V(1, Ui.T(name, 14, null, FontWeight.SemiBold, false), Ui.H(6, new Ellipse { Width = 8, Height = 8, Fill = dot, VerticalAlignment = VerticalAlignment.Center }, Ui.T(status, 12, Ui.Text3, FontWeight.Normal, false)))), 12);
        var dock = new DockPanel { Margin = new Thickness(14, 18) };
        DockPanel.SetDock(stack, Dock.Top); DockPanel.SetDock(account, Dock.Bottom);
        dock.Children.Add(stack); dock.Children.Add(account); dock.Children.Add(new Border());
        return dock;
    }

    private static Button LinkRow(string icon, string label, string url)
    {
        var g = new Grid { ColumnDefinitions = new ColumnDefinitions("28,*,Auto") };
        g.Children.Add(Icons.Of(icon, Ui.Text3, 16));
        var l = Ui.T(label, 13, Ui.Text2, FontWeight.Normal, false); Grid.SetColumn(l, 1); g.Children.Add(l);
        var ext = Icons.Of(Icons.External, Ui.Text3, 13); Grid.SetColumn(ext, 2); g.Children.Add(ext);
        var b = new Button { Content = g, HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch, Background = Brushes.Transparent, BorderThickness = new Thickness(0), Padding = new Thickness(14, 7) };
        b.Click += (_, _) => Open(url);
        return b;
    }

    private static void Open(string target) { try { Process.Start(new ProcessStartInfo(target) { UseShellExecute = true }); } catch { } }

    // ================================================================ shared parts

    private static Control CardHeader(string icon, string title, string sub, Control? right = null)
    {
        var left = Ui.H(14, new Border { Width = 44, Height = 44, CornerRadius = new CornerRadius(13), Background = Ui.AccentSoft, Child = new Viewbox { Width = 21, Height = 21, Child = Icons.Of(icon, Ui.AccentText, 20) } },
            sub.Length > 0 ? Ui.V(1, Ui.T(title, 17, null, FontWeight.Bold, false), Ui.T(sub, 12.5, Ui.Text3, FontWeight.Normal, false)) : Ui.T(title, 17, null, FontWeight.Bold, false));
        foreach (var c in left.Children) c.VerticalAlignment = VerticalAlignment.Center;
        return right is null ? left : Ui.Row(left, right);
    }

    private static Button TextLink(string text, Action act)
    {
        var b = new Button { Content = Ui.H(6, Ui.T(text, 13, Ui.AccentText, FontWeight.SemiBold, false), Icons.Of(Icons.Chevron, Ui.AccentText, 13, 2.2)), Background = Brushes.Transparent, BorderThickness = new Thickness(0), Padding = new Thickness(4) };
        b.Click += (_, _) => act();
        return b;
    }

    private static Control ModeChip(string config)
    {
        var (t, bg) = config.StartsWith("playground") ? ("PG", "#1d3a6b") : ("BR", "#3b2a7a");
        return new Border { Background = Ui.B(bg), CornerRadius = new CornerRadius(6), Padding = new Thickness(7, 1), Child = Ui.T(t, 11, Brushes.White, FontWeight.Bold, false) };
    }

    private Control ServerTable(int max)
    {
        var rows = Ui.V(0);
        var cols = "26,2.2*,112,80,76,72";
        var head = new Grid { ColumnDefinitions = new ColumnDefinitions(cols), Margin = new Thickness(0, 0, 0, 6) };
        string[] heads = { "", "NAME", "STATUS", "MODE", "PLAYERS", "PING" };
        for (int i = 1; i < heads.Length; i++) { var h = Ui.T(heads[i], 11, Ui.Text3, FontWeight.SemiBold, false); Grid.SetColumn(h, i); head.Children.Add(h); }
        rows.Children.Add(head);
        var list = _c.Servers.OrderByDescending(x => x.Status == "online").ThenByDescending(x => x.Players).Take(max).ToList();
        if (list.Count == 0) rows.Children.Add(Ui.T(_c.State == LinkState.SignedIn ? "No servers listed yet." : "Connecting...", 13, Ui.Text3));
        bool first = true;
        foreach (var sv in list)
        {
            var g = new Grid { ColumnDefinitions = new ColumnDefinitions(cols), Margin = new Thickness(0, 9) };
            if (first && sv.Status == "online") { var star = Icons.Of(Icons.Star, Ui.Warn, 15, 0, true); star.VerticalAlignment = VerticalAlignment.Center; g.Children.Add(star); }
            first = false;
            var nm = Ui.V(0, Ui.T(sv.Name, 14, null, FontWeight.SemiBold, false), Ui.T($"{sv.Ip}:{sv.Port}", 11.5, Ui.Text3, FontWeight.Normal, false)); Grid.SetColumn(nm, 1); g.Children.Add(nm);
            var st = sv.Status != "online" ? Ui.Pill("Offline", Ui.Crit, Ui.CritSoft) : sv.InMatch ? Ui.Pill("In match", Ui.AccentText, Ui.AccentSoft) : Ui.Pill("Online", Ui.Good, Ui.GoodSoft);
            st.HorizontalAlignment = HorizontalAlignment.Left; Grid.SetColumn(st, 2); g.Children.Add(st);
            var modes = Ui.H(5, sv.Modes.Select(m => m.StartsWith("playground") ? "playground" : "br").Distinct().Select(ModeChip).ToArray()); modes.VerticalAlignment = VerticalAlignment.Center; Grid.SetColumn(modes, 3); g.Children.Add(modes);
            var pl = Ui.H(6, Icons.Of(Icons.Users, Ui.Text3, 15), Ui.T($"{sv.Players}", 13, Ui.Text2, FontWeight.Medium, false)); pl.VerticalAlignment = VerticalAlignment.Center; Grid.SetColumn(pl, 4); g.Children.Add(pl);
            var ms = sv.Status == "online" ? Pinger.Get(sv.Ip) : null;
            var pg = Ui.T(ms is null ? "-" : ms < 1 ? "< 1 ms" : $"{ms} ms", 13, ms is null ? Ui.Text3 : ms < 60 ? Ui.Good : ms < 120 ? Ui.Warn : Ui.Crit, FontWeight.Medium, false); pg.VerticalAlignment = VerticalAlignment.Center; Grid.SetColumn(pg, 5); g.Children.Add(pg);
            rows.Children.Add(Ui.Divider());
            rows.Children.Add(g);
        }
        return rows;
    }

    // ================================================================ pages

    private Control PlayPage()
    {
        var signedIn = _c.State == LinkState.SignedIn;
        var found = Game.Found(_s);
        var name = _c.Name.Length > 0 ? _c.Name : _s.PlayerName;

        var conn = signedIn ? Ui.Pill(_s.IsHost ? "Backend connected" : "Connected", Ui.Good, Ui.GoodSoft) : _c.State == LinkState.Connecting ? Ui.Pill("Connecting", Ui.Warn, Ui.WarnSoft) : Ui.Pill("Offline", Ui.Crit, Ui.CritSoft);
        var ver = new Border { Background = Ui.Surface2, BorderBrush = Ui.Line, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(999), Padding = new Thickness(11, 3), VerticalAlignment = VerticalAlignment.Center, Child = Ui.T("v" + Program.Version, 12, Ui.Text2, FontWeight.SemiBold, false) };
        var header = Ui.Row(Ui.V(2, Ui.T($"Welcome back{(name.Length > 0 ? ", " + name : "")}!", 26, null, FontWeight.Bold), Ui.T($"Play on {_s.CommunityName}" + (_s.IsHost ? " or manage your self-hosted setup." : "."), 14, Ui.Text2)), Ui.H(8, conn, ver));

        // ---- hero
        string label = _running ? "Playing" : _launching ? "Starting..." : "Play Rumbleverse";
        var playBtn = new Button
        {
            Content = Ui.H(12, Icons.Of(Icons.Play, Brushes.White, 18, 0, true), Ui.T(label, 16, Brushes.White, FontWeight.Bold, false)), Height = 54, Padding = new Thickness(26, 0),
            CornerRadius = new CornerRadius(12, 0, 0, 12), BorderThickness = new Thickness(0), VerticalContentAlignment = VerticalAlignment.Center,
            Background = Ui.Accent2,
            IsEnabled = signedIn && found && !_running && !_launching,
        };
        playBtn.Click += (_, _) => Play();
        var more = new Button { Content = Icons.Of(Icons.ChevronDown, Brushes.White, 16, 2.2), Width = 44, Height = 54, CornerRadius = new CornerRadius(0, 12, 12, 0), Background = Ui.B("#c25cf2"), BorderThickness = new Thickness(1, 0, 0, 0), BorderBrush = Ui.B("#66ffffff"), HorizontalContentAlignment = HorizontalAlignment.Center, VerticalContentAlignment = VerticalAlignment.Center };
        var repair = Ui.Btn("Put game files in place"); repair.Click += (_, _) => { more.Flyout?.Hide(); var err = Game.Prepare(_s); Toast(err ?? "Game files are in place", err is not null); };
        var folder = Ui.Btn("Open game folder"); folder.Click += (_, _) => { more.Flyout?.Hide(); if (Game.Win64For(_s.GameExe) is { Length: > 0 } w) Open(w); };
        more.Flyout = new Flyout { Placement = PlacementMode.BottomEdgeAlignedRight, Content = Ui.V(8, repair, folder) };
        var voice = Ui.Switch(_s.Voice);
        voice.IsCheckedChanged += (_, _) => { _s.Voice = voice.IsChecked == true; _s.Save(); Toast(_s.Voice ? "Voice chat on for your next game" : "Voice chat off"); };
        var voiceRow = Ui.H(10, Icons.Of(Icons.Mic, Brushes.White, 18), Ui.T("Voice Chat", 14, Brushes.White, FontWeight.Medium, false), voice);
        foreach (var c in voiceRow.Children) c.VerticalAlignment = VerticalAlignment.Center;
        var voiceBox = new Border { Background = Ui.B("#cc140f22"), BorderBrush = Ui.B("#33ffffff"), BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(12), Height = 54, Padding = new Thickness(16, 0), Child = voiceRow };
        var hint = !signedIn ? (_c.Error.Length > 0 ? _c.Error : "Connecting to the community...") : !found ? "Rumbleverse wasn't found - pick it in Library." : _running ? "Rumbleverse is running - queue inside the game." : "Ready to launch";

        var heroText = Ui.V(8,
            Ui.T("rVclient", 18, Ui.B("#d9ccff"), FontWeight.Bold, false),
            Ui.T(_s.CommunityName.ToUpperInvariant(), 44, Brushes.White, FontWeight.Black),
            Ui.T(hint, 17, Ui.B("#e6ddff"), FontWeight.Medium),
            Ui.Gap(12), Ui.H(14, Ui.H(0, playBtn, more), voiceBox));
        heroText.Margin = new Thickness(40, 30, 0, 30);
        heroText.MaxWidth = 600; heroText.HorizontalAlignment = HorizontalAlignment.Left;
        var shade = new Border { Background = new LinearGradientBrush { StartPoint = new RelativePoint(0, 0, RelativeUnit.Relative), EndPoint = new RelativePoint(1, 0, RelativeUnit.Relative),
            GradientStops = { new GradientStop(Color.Parse("#f2180f33"), 0), new GradientStop(Color.Parse("#c0180f33"), .42), new GradientStop(Color.Parse("#00180f33"), .75) } } };
        var heroGrid = new Grid { MinHeight = 270 };
        heroGrid.Children.Add(Art.Skyline()); heroGrid.Children.Add(shade); heroGrid.Children.Add(heroText);
        var hero = new Border { CornerRadius = new CornerRadius(18), ClipToBounds = true, BorderBrush = Ui.B("#7a5cf0"), BorderThickness = new Thickness(1), Child = heroGrid };

        // ---- servers + setup
        var servers = Ui.Card(Ui.V(14, CardHeader(Icons.Server, "Servers", _s.IsHost ? "Run, monitor and manage your servers." : "Your community's game servers.", TextLink("View all servers", () => Go("servers"))), ServerTable(4)), 20);
        Control setup;
        if (_s.IsHost)
        {
            var changeB = Ui.Btn("Change backend"); changeB.Click += (_, _) => ShowConnect("");
            var logsB = Ui.Btn("Open logs"); logsB.Click += (_, _) => Go("logs");
            var manageB = Ui.Btn("Admin panel", true); manageB.Click += (_, _) => Open(_s.AdminUrl);
            foreach (var bt in new[] { changeB, logsB, manageB }) bt.Margin = new Thickness(0, 0, 8, 8);
            setup = Ui.Card(Ui.V(14, CardHeader(Icons.Library, "Your Setup", "Status of your rVclient environment."),
                Ui.Card(Ui.V(12,
                    Ui.Row(Ui.H(10, Icons.Of(Icons.Server, Ui.Text2, 18), Ui.T("Backend", 14, null, FontWeight.SemiBold, false), Ui.T("Local backend", 13, Ui.Text3, FontWeight.Normal, false)), signedIn ? Ui.Pill("Running", Ui.Good, Ui.GoodSoft) : Ui.Pill("Not answering", Ui.Crit, Ui.CritSoft)),
                    Ui.Divider(),
                    Ui.Row(Ui.H(10, Icons.Of(Icons.File, Ui.Text2, 18), Ui.T("Game files", 14, null, FontWeight.SemiBold, false), Ui.T(found ? "Rumbleverse (ready)" : "Game not found", 13, Ui.Text3, FontWeight.Normal, false)), found ? Ui.Pill("Ready", Ui.Good, Ui.GoodSoft) : Ui.Pill("Missing", Ui.Warn, Ui.WarnSoft))), 14),
                new WrapPanel { Children = { changeB, logsB, manageB } }), 20);
        }
        else
        {
            var changeB = Ui.Btn("Change community"); changeB.Click += (_, _) => ShowConnect("");
            setup = Ui.Card(Ui.V(14, CardHeader(Icons.Library, "Your Community", Community.HostOf(_s.GameApiUrl)),
                Ui.Card(Ui.V(12,
                    Ui.Row(Ui.T("Account", 14, null, FontWeight.SemiBold, false), Ui.T(name, 13, Ui.Text2, FontWeight.Medium, false)), Ui.Divider(),
                    Ui.Row(Ui.T("Game files", 14, null, FontWeight.SemiBold, false), found ? Ui.Pill("Ready", Ui.Good, Ui.GoodSoft) : Ui.Pill("Missing", Ui.Warn, Ui.WarnSoft))), 14),
                Ui.H(8, changeB)), 20);
        }
        var row1 = new Grid { ColumnDefinitions = new ColumnDefinitions("1.45*,18,*") };
        row1.Children.Add(servers); Grid.SetColumn(setup, 2); row1.Children.Add(setup);

        // ---- friends + system
        var on = _c.Friends.Where(f => f.Online).ToList();
        var addF = Ui.Btn("Add friend"); addF.Click += (_, _) => Go("friends");
        Control friendsBody = on.Count == 0
            ? Ui.Card(Ui.H(18, Icons.Of(Icons.Users, Ui.Text3, 44, 1.4), Ui.V(6, Ui.T("No friends online", 14, null, FontWeight.SemiBold), Ui.T("Add friends to see when they're playing.", 12.5, Ui.Text3), addF)), 18)
            : Ui.V(10, on.Take(5).Select(f => (Control)Ui.Row(Ui.H(10, Ui.Avatar(f.Name, 30), Ui.T(f.Name, 14, null, FontWeight.Medium, false)), Ui.Pill("Online", Ui.Good, Ui.GoodSoft))).ToArray());
        var friends = Ui.Card(Ui.V(14, CardHeader(Icons.Users, "Friends", "Who's online right now.", TextLink("View friends", () => Go("friends"))), friendsBody), 20);
        Control row2;
        if (_s.IsHost)
        {
            var tiles = _sysTiles = new UniformGrid { Columns = 4 };
            FillSystemTiles();
            var sys = Ui.Card(Ui.V(14, CardHeader(Icons.Pulse, "System Overview", "Live usage of this PC - your servers and backend run here."), tiles), 20);
            var g = new Grid { ColumnDefinitions = new ColumnDefinitions("*,18,1.6*") };
            g.Children.Add(friends); Grid.SetColumn(sys, 2); g.Children.Add(sys);
            row2 = g;
        }
        else row2 = friends;

        // ---- latest update
        var latest = _c.News.FirstOrDefault();
        var updates = Ui.Card(Ui.Row(CardHeader(Icons.Megaphone, "Latest Updates", "News and announcements from your community."),
            latest is null ? Ui.T("No news yet", 13, Ui.Text3, FontWeight.Normal, false)
                : new Border { Background = Ui.Surface2, BorderBrush = Ui.Line, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(10), Padding = new Thickness(12, 8), MaxWidth = 640,
                    Child = Ui.H(10, Ui.Pill(latest.Priority == "ESNP_High" ? "Important" : "News", Ui.AccentText, Ui.AccentSoft), Ui.T(latest.Title + (latest.Message.Length > 0 ? " - " + latest.Message.Split('\n')[0] : ""), 13, Ui.Text, FontWeight.Medium, false)) }), 16);

        return Ui.V(18, header, hero, row1, row2, updates);
    }

    // The host's System Overview tiles: refreshed in place every few seconds (the rest of the page stays as it is).
    private void FillSystemTiles()
    {
        if (_sysTiles is null) return;
        static Control Tile(string icon, string label, string value, Control? spark) => Ui.Card(Ui.V(8, Ui.H(8, Icons.Of(icon, Ui.Text2, 16), Ui.T(label, 12.5, Ui.Text2, FontWeight.Medium, false)), Ui.T(value, 19, null, FontWeight.Bold, false), spark ?? new Border { Height = 26 }), 14);
        var up = _stats.Uptime;
        _sysTiles.Children.Clear();
        foreach (var t in new[] {
            Tile(Icons.Cpu, "CPU", _stats.CpuPct is { } c ? $"{c:0}%" : "-", Art.Spark(_stats.CpuHistory, Ui.B("#c77dff"), 100)),
            Tile(Icons.Memory, _stats.MemTotalGb > 0 ? $"Memory · {_stats.MemTotalGb:0} GB" : "Memory", _stats.MemTotalGb > 0 ? $"{_stats.MemUsedGb:0.0} GB" : "-", Art.Spark(_stats.MemHistory, Ui.B("#5ea7ff"), 100)),
            Tile(Icons.Network, "Network", _stats.NetMbps is { } n ? $"{n:0.0} Mbps" : "-", Art.Spark(_stats.NetHistory, Ui.Good)),
            Tile(Icons.Clock, "Uptime", up.TotalDays >= 1 ? $"{(int)up.TotalDays}d {up.Hours}h" : $"{up.Hours}h {up.Minutes}m", null) })
        { t.Margin = new Thickness(0, 0, 10, 0); _sysTiles.Children.Add(t); }
    }

    private void Play()
    {
        _launching = true;
        Render();
        var err = Game.Start(_s, _c.Name, _s.Token, _c.HostKey);
        if (err is not null) { _launching = false; Toast(err, true); Render(); return; }
        Toast("Starting Rumbleverse...");
        DispatcherTimer.RunOnce(() => { if (!_running) { _launching = false; Render(); } }, TimeSpan.FromSeconds(60));
    }

    private static Control PageHeader(string title, string sub, Control? right = null)
    {
        var left = Ui.V(2, Ui.T(title, 26, null, FontWeight.Bold), Ui.T(sub, 14, Ui.Text2));
        return right is null ? left : Ui.Row(left, right);
    }

    private Control ServersPage()
    {
        var refresh = Ui.Btn("Refresh"); refresh.Click += async (_, _) => await _c.RefreshServersAsync();
        return Ui.V(18, PageHeader("Servers", "Your community's game servers. Queue for a mode inside the game.", refresh), Ui.Card(ServerTable(100), 20));
    }

    private Control FriendsPage()
    {
        var box = Ui.Input("Player name"); box.Width = 260;
        var add = Ui.Btn("Add friend", true);
        async Task Add() { var n = (box.Text ?? "").Trim(); if (n.Length == 0) return; await _c.AddFriendAsync(n); box.Text = ""; }
        add.Click += async (_, _) => await Add();
        box.KeyDown += async (_, e) => { if (e.Key == Key.Enter) await Add(); };
        var page = Ui.V(18, PageHeader("Friends", "Party up with them inside the game.", Ui.H(8, box, add)));
        if (_c.Requests.Count > 0)
        {
            var req = Ui.V(10, Ui.T("Friend requests", 17, null, FontWeight.Bold));
            foreach (var r in _c.Requests)
            {
                var yes = Ui.Btn("Accept", true, 34); yes.Click += async (_, _) => await _c.AcceptAsync(r.Id);
                var no = Ui.Btn("Decline", false, 34); no.Click += async (_, _) => await _c.DeclineAsync(r.Id);
                req.Children.Add(Ui.Card(Ui.Row(Ui.H(12, Ui.Avatar(r.Name, 34), Ui.T(r.Name, 14, null, FontWeight.SemiBold, false)), Ui.H(8, yes, no)), 14));
            }
            page.Children.Add(req);
        }
        var list = Ui.V(8, Ui.T($"Friends ({_c.Friends.Count})", 17, null, FontWeight.Bold));
        if (_c.Friends.Count == 0) list.Children.Add(Ui.Card(Ui.T("No friends yet - add someone by their player name.", 13, Ui.Text3)));
        foreach (var f in _c.Friends)
        {
            var remove = Ui.Btn("Remove", false, 34); remove.Click += async (_, _) => await _c.RemoveFriendAsync(f.Id);
            list.Children.Add(Ui.Card(Ui.Row(Ui.H(12, Ui.Avatar(f.Name, 34), Ui.V(1, Ui.T(f.Name, 14, null, FontWeight.SemiBold, false), Ui.T(f.Online ? "Online" : "Offline", 12, f.Online ? Ui.Good : Ui.Text3, FontWeight.Normal, false))), remove), 14));
        }
        page.Children.Add(list);
        return page;
    }

    private Control LibraryPage()
    {
        var win64 = Game.Win64For(_s.GameExe);
        var pick = Ui.Btn("Change..."); pick.Click += async (_, _) => { if (await PickGameAsync() is { } err) Toast(err, true); };
        var folder = Ui.Btn("Open folder"); folder.Click += (_, _) => { if (win64.Length > 0) Open(win64); };
        var repair = Ui.Btn("Put game files in place", true); repair.Click += (_, _) => { var err = Game.Prepare(_s); Toast(err ?? "Game files are in place", err is not null); Render(); };
        Control FileRow(string file, string what)
        {
            var path = win64.Length > 0 ? Path.Combine(win64, file) : "";
            var ok = path.Length > 0 && File.Exists(path);
            var note = file == "Client.dll" && ok ? (File.Exists(path + ".selfhost") ? "self-host version in place" : "another launcher's version - swapped at Play") : ok ? "present" : "added at Play";
            return Ui.Row(Ui.V(1, Ui.T(file, 14, null, FontWeight.SemiBold, false), Ui.T(what, 12, Ui.Text3, FontWeight.Normal, false)),
                Ui.H(10, Ui.T(note, 12.5, Ui.Text2, FontWeight.Normal, false), ok ? Ui.Pill("OK", Ui.Good, Ui.GoodSoft) : Ui.Pill("Missing", Ui.Warn, Ui.WarnSoft)));
        }
        return Ui.V(18, PageHeader("Library", "Your copy of Rumbleverse and the rVclient files in it."),
            Ui.Card(Ui.V(14, CardHeader(Icons.Folder, "Rumbleverse", win64.Length > 0 ? win64 : "Not found - pick your game"), Ui.H(8, pick, folder, repair)), 20),
            Ui.Card(Ui.V(12, Ui.T("Game files", 17, null, FontWeight.Bold),
                FileRow("Client.dll", "rVclient's game mod (the self-host version)"), Ui.Divider(),
                FileRow("dxgi.dll", "Loads rVclient into the game"), Ui.Divider(),
                FileRow("cnfg", "The loader's file list"), Ui.Divider(),
                FileRow("odin.dll", "Proximity voice chat")), 20),
            Ui.T("Shared with the official rVclient launcher? Each launcher puts its own Client.dll in place before the game starts; this one puts the previous one back when the game closes.", 12.5, Ui.Text3));
    }

    private Control SettingsPage()
    {
        var change = Ui.Btn("Change community"); change.Click += (_, _) => ShowConnect("");
        var voice = Ui.Switch(_s.Voice); voice.IsCheckedChanged += (_, _) => { _s.Voice = voice.IsChecked == true; _s.Save(); };
        var rename = Ui.Input("New name", _c.Name); rename.Width = 220;
        var save = Ui.Btn("Rename"); save.Click += async (_, _) => { if ((rename.Text ?? "").Trim() is { Length: >= 3 } n && n != _c.Name) await _c.RenameAsync(n); };
        var openLog = Ui.Btn("Open settings folder"); openLog.Click += (_, _) => Open(Settings.Folder);
        Control Section(string icon, string title, params Control[] rows) => Ui.Card(Ui.V(16, CardHeader(icon, title, ""), Ui.V(14, rows)), 20);
        Control Line(string label, string value, Control? action = null) => Ui.Row(Ui.V(2, Ui.T(label, 12.5, Ui.Text3), Ui.T(value, 14, null, FontWeight.Medium)), action ?? new Border());
        return Ui.V(16, PageHeader("Settings", $"rVclient Self-Host {Program.Version} · {Platform.Name}"),
            Section(Icons.Server, "Community", Line("Playing on", $"{_s.CommunityName} · {Community.HostOf(_s.GameApiUrl)}", change)),
            Section(Icons.User, "Account", Line("Player name", _c.Name.Length > 0 ? _c.Name : _s.PlayerName), Ui.H(8, rename, save)),
            Section(Icons.Mic, "Voice chat", Ui.Row(Ui.V(2, Ui.T("Proximity voice in your next game", 14, null, FontWeight.Medium), Ui.T("Your community must have voice chat set up.", 12.5, Ui.Text3)), voice)),
            Section(Icons.File, "Files", Line("Settings and log", Settings.Folder, openLog)),
            Ui.T("rVclient Self-Host is open source (GPL-3.0). It is not the official rVclient launcher and never connects to the official service.", 12.5, Ui.Text3));
    }

    private Control BackendPage()
    {
        var port = Uri.TryCreate(_s.GameApiUrl, UriKind.Absolute, out var u) ? u.Port : 9977;
        var invite = $"rvclient-selfhost://connect/{Community.HostOf(_s.GameApiUrl)}:{port}";
        var copy = Ui.Btn("Copy invite link"); copy.Click += async (_, _) => { if (Clipboard is { } cb) { await cb.SetTextAsync(invite); Toast("Invite link copied"); } };
        var admin = Ui.Btn("Open admin panel", true); admin.Click += (_, _) => Open(_s.AdminUrl);
        Control Line(string label, string value) => Ui.Row(Ui.T(label, 13, Ui.Text3, FontWeight.Normal, false), Ui.T(value, 13.5, null, FontWeight.Medium, false));
        return Ui.V(18, PageHeader("Backend", "The community backend running on this PC.", admin),
            Ui.Card(Ui.V(12, CardHeader(Icons.Terminal, _s.CommunityName, _c.State == LinkState.SignedIn ? "Running - this launcher is connected to it" : "Not answering"),
                Line("Game API", _s.GameApiUrl), Ui.Divider(), Line("Launcher service", _s.LauncherUrl), Ui.Divider(), Line("Admin panel", _s.AdminUrl), Ui.Divider(),
                Line("Servers online", $"{_c.Servers.Count(x => x.Status == "online")} of {_c.Servers.Count}")), 20),
            Ui.Card(Ui.V(12, CardHeader(Icons.Link, "Invite players", "Players open this link in rVclient Self-Host, or type the address."), Ui.T(invite, 13, Ui.AccentText), copy,
                Ui.T("This address only works on this PC. For players elsewhere, set publicGameUrl / publicLauncherUrl in the backend's settings.json - the admin panel then shows the invite to share.", 12.5, Ui.Text3)), 20));
    }

    private Control LogsPage()
    {
        string text;
        try
        {
            var p = Path.Combine(Settings.Folder, "launcher.log");
            text = File.Exists(p) ? string.Join("\n", File.ReadLines(p).TakeLast(200)) : "(no log yet)";
        }
        catch (Exception ex) { text = ex.Message; }
        var open = Ui.Btn("Open folder"); open.Click += (_, _) => Open(Settings.Folder);
        var refresh = Ui.Btn("Refresh"); refresh.Click += (_, _) => Render();
        return Ui.V(18, PageHeader("Logs", "This launcher's log. The backend's own log is in its console window.", Ui.H(8, refresh, open)),
            Ui.Card(new SelectableTextBlock { Text = text, FontFamily = new FontFamily("Cascadia Mono, Consolas, monospace"), FontSize = 12, Foreground = Ui.Text2, TextWrapping = TextWrapping.Wrap }, 18));
    }

    // ================================================================ onboarding

    private Control ConnectPage(string error)
    {
        var box = Ui.Input("play.example.com or 203.0.113.10:9977");
        var status = Ui.T(error, 13, Ui.Crit);
        var go = Ui.Btn("Connect", true, 42);
        async Task Connect()
        {
            go.IsEnabled = false; status.Foreground = Ui.Text3; status.Text = "Looking it up...";
            try { UseCommunity(await Community.FindAsync(box.Text ?? "")); }
            catch (Exception ex) { status.Foreground = Ui.Crit; status.Text = ex.Message; }
            finally { go.IsEnabled = true; }
        }
        go.Click += async (_, _) => await Connect();
        box.KeyDown += async (_, e) => { if (e.Key == Key.Enter) await Connect(); };
        Dispatcher.UIThread.Post(() => box.Focus());
        return Ui.Card(Ui.V(14, Ui.T("Connect to a community", 24, null, FontWeight.Bold),
            Ui.T("Type the address your community's host gave you, or open their invite link. A community running on this PC is found by itself.", 14, Ui.Text2),
            box, Ui.H(12, go), status,
            Ui.T("rVclient Self-Host is not the official rVclient launcher and never connects to the official service.", 12, Ui.Text3)), 28);
    }

    public void ShowConnect(string prefill)
    {
        if (!_s.HasCommunity) { Render(); return; }
        var dlg = new Window { Title = "Change community", Width = 460, SizeToContent = SizeToContent.Height, CanResize = false, Background = Ui.Surface, WindowStartupLocation = WindowStartupLocation.CenterOwner };
        var box = Ui.Input("Address", prefill);
        var status = Ui.T("", 13, Ui.Crit);
        var go = Ui.Btn("Switch", true);
        var cancel = Ui.Btn("Cancel");
        go.Click += async (_, _) =>
        {
            go.IsEnabled = false; status.Foreground = Ui.Text3; status.Text = "Looking it up...";
            try { var info = await Community.FindAsync(box.Text ?? ""); dlg.Close(); UseCommunity(info); }
            catch (Exception ex) { status.Foreground = Ui.Crit; status.Text = ex.Message; go.IsEnabled = true; }
        };
        cancel.Click += (_, _) => dlg.Close();
        dlg.Content = new Border { Padding = new Thickness(24), Child = Ui.V(14, Ui.T("Change community", 18, null, FontWeight.Bold),
            Ui.T($"Now: {_s.CommunityName}. Your account on each community is kept on this PC.", 13, Ui.Text2), box, status, Ui.H(8, go, cancel)) };
        _ = dlg.ShowDialog(this);
    }

    private Control AccountPage()
    {
        var box = Ui.Input("Your player name", _draftName.Length > 0 ? _draftName : _s.PlayerName);
        var status = Ui.T(_c.Error, 13, Ui.Crit);
        var go = Ui.Btn("Create account", true, 42);
        async Task Create()
        {
            var n = (box.Text ?? "").Trim();
            _draftName = n;
            if (n.Length < 3) { status.Text = "Pick a name of at least 3 characters."; return; }
            go.IsEnabled = false; status.Foreground = Ui.Text3; status.Text = "Creating your account...";
            await _c.CreateAccountAsync(n);
            await Task.Delay(1500);
            go.IsEnabled = true;
            if (_c.State == LinkState.NeedsAccount && _c.Error.Length == 0) { status.Foreground = Ui.Crit; status.Text = "No answer from the community - try again."; }
        }
        go.Click += async (_, _) => await Create();
        box.KeyDown += async (_, e) => { if (e.Key == Key.Enter) await Create(); };
        var change = Ui.Btn("Use another community");
        change.Click += (_, _) => { _c.Stop(); _s.LauncherUrl = _s.GameApiUrl = _s.AdminUrl = ""; _s.Save(); Render(); };
        Dispatcher.UIThread.Post(() => box.Focus());
        return Ui.Card(Ui.V(14, Ui.T($"Join {_s.CommunityName}", 24, null, FontWeight.Bold),
            Ui.T("Pick the name other players will see. Your account is saved on this PC - no password needed.", 14, Ui.Text2),
            box, Ui.H(10, go, change), status), 28);
    }

    private Control GamePage()
    {
        var status = Ui.T("", 13, Ui.Crit);
        var browse = Ui.Btn("Find Rumbleverse...", true, 42);
        browse.Click += async (_, _) => { if (await PickGameAsync() is { } err) status.Text = err; };
        return Ui.Card(Ui.V(14, Ui.T("Where is Rumbleverse?", 24, null, FontWeight.Bold),
            Ui.T("Pick your game's RumbleverseClient.exe (or its folder). rVclient Self-Host adds its game files there when you press Play and puts back anything it replaced when the game closes.", 14, Ui.Text2),
            Ui.H(10, browse), status), 28);
    }

    private async Task<string?> PickGameAsync()
    {
        var files = await StorageProvider.OpenFilePickerAsync(new FilePickerOpenOptions
        {
            Title = "Pick RumbleverseClient.exe", AllowMultiple = false,
            FileTypeFilter = new[] { new FilePickerFileType("Rumbleverse") { Patterns = new[] { "RumbleverseClient*.exe" } } },
        });
        var path = files.FirstOrDefault()?.TryGetLocalPath();
        if (path is null) return null;
        if (Game.Win64For(path).Length == 0) return "That isn't Rumbleverse - pick RumbleverseClient.exe in your game folder.";
        _s.GameExe = path; _s.Save();
        Log.Info($"game: {path}");
        Render();
        return null;
    }

    // ================================================================ toasts

    private void Toast(string text, bool bad = false)
    {
        var t = new Border
        {
            Background = Ui.Surface3, BorderBrush = bad ? Ui.Crit : Ui.Line, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(10),
            Padding = new Thickness(14, 10), MaxWidth = 380, Child = Ui.H(8, new Ellipse { Width = 8, Height = 8, Fill = bad ? Ui.Crit : Ui.Good, VerticalAlignment = VerticalAlignment.Center }, Ui.T(text, 13)),
        };
        _toasts.Children.Add(t);
        DispatcherTimer.RunOnce(() => _toasts.Children.Remove(t), TimeSpan.FromSeconds(bad ? 6 : 3.5));
    }
}
