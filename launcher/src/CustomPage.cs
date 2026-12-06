using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Input.Platform;
using Avalonia.Layout;
using Avalonia.Media;

namespace RVSelfHost;

/// <summary>The Custom match page: create one on this community, or join one with its 6-digit code. Only shown when the
/// connected community has custom matches.</summary>
public sealed partial class MainWindow
{
    private readonly GameBridge _bridge = new();
    private string _cmMode = "", _cmCode = "", _cmJoin = "";
    private bool _cmPicking;   // the time list is open: don't redraw under it
    private int _cmPlayers = -1, _cmBots = -1, _cmCountdown = 120;

    // The host also sees the page without a server, with what to do about it.
    private bool ShowCustom => _c.State == LinkState.SignedIn && _c.Custom is { } c && (c.State is not ("none" or "off") || c.Mine is not null || _s.IsHost);

    private void GoToMatch(string code, string mode)
    {
        _bridge.JoinMatch(code, mode.Length > 0 ? mode : "battleroyale-solo-restricted");
        if (_running) Toast("Joining - keep the game at its menu");
        else if (!_launching) Play();
        Render();
    }

    private void OnCustomCreated(string code, string mode)
    {
        _cmCode = "";
        Toast($"Match created. Your code: {Spaced(code)}");
        GoToMatch(code, mode);
    }

    private void OnBridgeResult(bool ok)
    {
        if (!ok) Toast("The game didn't take it - join with the code in the game: Settings > Social.", true);
        Render();
    }

    private static string Spaced(string code) => code.Length == 6 ? code[..3] + " " + code[3..] : code;

    private Control CustomPage()
    {
        var c = _c.Custom!;
        var page = Ui.V(18, PageHeader("Custom match", $"Private matches on {_s.CommunityName}. Only players with your code get in.", c.State switch
        {
            "ready" => Ui.Pill("Ready", Ui.Good, Ui.GoodSoft), "busy" => Ui.Pill(c.Mine is null ? "Busy" : "Your match is on", c.Mine is null ? Ui.Warn : Ui.AccentText, c.Mine is null ? Ui.WarnSoft : Ui.AccentSoft),
            "offline" => Ui.Pill("Server offline", Ui.Crit, Ui.CritSoft), _ => Ui.Pill("Not set up", Ui.Warn, Ui.WarnSoft),
        }));
        if (c.Mine is { } mine) page.Children.Add(MyMatchCard(mine));
        else page.Children.Add(c.State == "ready" ? CreateCard(c) : NoCreateCard(c));
        if (c.State is not ("none" or "off")) page.Children.Add(JoinCard());
        return page;
    }

    private Control NoCreateCard(CustomInfo c)
    {
        var (title, text) = c.State switch
        {
            "busy" => ("Every custom match server is in use", "You can create one when the match on it ends. This page updates by itself."),
            "offline" => ("The custom match server isn't running", _s.IsHost ? "Start it on the Servers page of your admin panel." : "Ask the community's host to start it. This page updates by itself."),
            "off" => ("Custom matches are switched off", "Switch them on in your admin panel: Matchmaking."),
            _ => ("No custom match server yet", "Add one in your admin panel: Matchmaking > Custom matches > Add server."),
        };
        var v = Ui.V(14, CardHeader(Icons.Server, title, text));
        if (_s.IsHost && c.State != "busy") { var open = Ui.Btn("Open admin panel", true); open.HorizontalAlignment = HorizontalAlignment.Left; open.Click += (_, _) => Open(_s.AdminUrl); v.Children.Add(open); }
        return Ui.Card(v, 20);
    }

    private Control MyMatchCard(CustomMatch m)
    {
        var copy = Ui.Btn("Copy code"); copy.Click += async (_, _) => { if (Clipboard is { } cb) { await cb.SetTextAsync(m.Code); Toast("Code copied"); } };
        var pending = _bridge.PendingCode == m.Code;
        var join = Ui.Btn(pending ? (_running ? "Waiting for the game's menu..." : "Starting the game...") : "Join my match", true);
        join.IsEnabled = !pending && m.State != "offline" && m.State != "inmatch";
        join.Click += (_, _) => GoToMatch(m.Code, m.Mode);
        var state = m.State switch
        {
            "inmatch" => Ui.Pill("In match", Ui.AccentText, Ui.AccentSoft), "lobby" => Ui.Pill("Lobby open", Ui.Good, Ui.GoodSoft),
            "preparing" => Ui.Pill("Getting ready", Ui.Warn, Ui.WarnSoft), _ => Ui.Pill("Server offline", Ui.Crit, Ui.CritSoft),
        };
        var code = new TextBlock { Text = Spaced(m.Code), FontSize = 46, FontWeight = FontWeight.Black, Foreground = Ui.Text, LetterSpacing = 4 };
        var v = Ui.V(16, CardHeader(Icons.Star, "Your match", $"{m.Label} · {m.Players} of {m.MaxPlayers} players" + (m.Bots > 0 ? $" · {m.Bots} bots" : ""), state),
            Ui.V(2, Ui.T("Send this code to your players", 12.5, Ui.Text3), code), Ui.H(8, join, copy));
        if (_c.CustomError.Length > 0) v.Children.Add(Ui.T(_c.CustomError, 13, Ui.Crit));
        return Ui.Card(v, 20);
    }

    private Control CreateCard(CustomInfo c)
    {
        if (!c.Modes.Any(m => m.Id == _cmMode)) _cmMode = c.Modes.Count > 0 ? c.Modes[0].Id : "";
        if (_cmPlayers < 0) { _cmPlayers = Math.Clamp(c.MaxPlayers, 2, 40); _cmBots = Math.Clamp(c.Bots, 0, 40 - _cmPlayers); }
        var modes = new WrapPanel();
        foreach (var m in c.Modes)
        {
            var size = m.TeamSize switch { 1 => "Solos", 2 => "Duos", 3 => "Trios", _ => "Squads" };
            var b = Ui.Btn(size, m.Id == _cmMode); b.Margin = new Thickness(0, 0, 8, 0); b.MinWidth = 96; b.HorizontalContentAlignment = HorizontalAlignment.Center;
            b.Click += (_, _) => { _cmMode = m.Id; Render(); };
            modes.Children.Add(b);
        }
        Control Field(string label, Control input) => Ui.V(6, Ui.T(label, 12.5, Ui.Text2, FontWeight.Medium), input);
        var botsLine = Ui.T(BotsText(), 13, Ui.Text3);
        Action refresh = () => { };   // 40 places in all: more of one leaves fewer of the other
        Control Stepper(Func<int> get, Action<int> set, int min, Func<int> max)
        {
            var val = Ui.T(get().ToString(), 15, null, FontWeight.Bold, false);
            val.Width = 44; val.TextAlignment = TextAlignment.Center; val.VerticalAlignment = VerticalAlignment.Center;
            refresh += () => val.Text = get().ToString();
            RepeatButton Step(string t, int by)
            {
                var r = new RepeatButton { Content = Ui.T(t, 17, null, FontWeight.Bold, false), Width = 40, Height = 40, CornerRadius = new CornerRadius(11), Background = Ui.Surface3, BorderBrush = Ui.Line, BorderThickness = new Thickness(1), HorizontalContentAlignment = HorizontalAlignment.Center, VerticalContentAlignment = VerticalAlignment.Center };
                r.Click += (_, _) => { set(Math.Clamp(get() + by, min, max())); botsLine.Text = BotsText(); };
                return r;
            }
            return Ui.H(4, Step("-", -1), val, Step("+", 1));
        }
        var players = Stepper(() => _cmPlayers, v => { _cmPlayers = v; _cmBots = Math.Min(_cmBots, 40 - v); refresh(); }, 2, () => 40);
        var bots = Stepper(() => _cmBots, v => { _cmBots = v; _cmPlayers = Math.Min(_cmPlayers, 40 - v); refresh(); }, 0, () => 38);
        var times = new (string Label, int Sec)[] { ("1 minute", 60), ("2 minutes", 120), ("3 minutes", 180), ("5 minutes", 300), ("10 minutes", 600) };
        var timer = new ComboBox { Width = 150, Height = 40, CornerRadius = new CornerRadius(11), Background = Ui.Surface2, BorderBrush = Ui.Line, ItemsSource = times.Select(t => t.Label).ToList(), SelectedIndex = Math.Max(0, Array.FindIndex(times, t => t.Sec == _cmCountdown)) };
        timer.DropDownOpened += (_, _) => _cmPicking = true;
        timer.DropDownClosed += (_, _) => _cmPicking = false;
        timer.SelectionChanged += (_, _) => { if (timer.SelectedIndex >= 0) _cmCountdown = times[timer.SelectedIndex].Sec; };
        var code = Ui.Input("Random", _cmCode); code.Width = 130; code.MaxLength = 6; code.TextChanged += (_, _) => _cmCode = code.Text ?? "";
        var err = Ui.T(_c.CustomError, 13, Ui.Crit);
        var create = Ui.Btn(_running ? "Create and join" : "Create and play", true, 44);
        create.HorizontalAlignment = HorizontalAlignment.Left;
        create.IsEnabled = _cmMode.Length > 0;
        create.Click += async (_, _) =>
        {
            var k = (code.Text ?? "").Replace(" ", "").Trim();
            if (k.Length > 0 && (k.Length != 6 || !k.All(char.IsAsciiDigit))) { err.Text = "The code must be 6 digits, or empty for a random one."; return; }
            err.Text = "";
            create.IsEnabled = false;
            _ = Avalonia.Threading.DispatcherTimer.RunOnce(() => create.IsEnabled = true, TimeSpan.FromSeconds(3));
            create.Focus();   // out of the code box, so the page can redraw
            await _c.CreateCustomAsync(_cmMode, k, _cmPlayers, _cmBots, _cmCountdown);
        };
        var row = new WrapPanel();
        foreach (var f in new[] { Field("Players (up to)", players), Field("Bots", bots), Field("Time to join", timer), Field("Code (6 digits)", code) }) { f.Margin = new Thickness(0, 0, 26, 12); row.Children.Add(f); }
        return Ui.Card(Ui.V(16, CardHeader(Icons.Star, "Create a match", "Pick a mode, then share the code with your players."), Field("Mode", modes), row, botsLine, err, create), 20);
    }

    private string BotsText() => _cmBots == 0 ? "No bots: at least two players (or teams) are needed, or the match ends as soon as it starts." : $"{_cmBots} bots join the match. Players and bots together are at most 40.";

    private Control JoinCard()
    {
        var code = Ui.Input("6-digit code", _cmJoin); code.Width = 180; code.MaxLength = 7; code.TextChanged += (_, _) => _cmJoin = code.Text ?? "";
        var err = Ui.T("", 13, Ui.Crit);
        var join = Ui.Btn(_running ? "Join" : "Play and join", true, 40);
        void Join()
        {
            var k = (code.Text ?? "").Replace(" ", "").Trim();
            if (k.Length != 6 || !k.All(char.IsAsciiDigit)) { err.Text = "The code is 6 digits."; return; }
            err.Text = ""; code.Text = "";
            join.Focus();
            GoToMatch(k, "");
        }
        join.Click += (_, _) => Join();
        code.KeyDown += (_, e) => { if (e.Key == Avalonia.Input.Key.Enter) Join(); };
        var v = Ui.V(14, CardHeader(Icons.Users, "Join a match", "Got a code from a friend? You can also use it in the game: Settings > Social."), Ui.H(8, code, join), err);
        if (_bridge.PendingCode is { Length: > 0 } p && p != _c.Custom?.Mine?.Code)
        {
            var cancel = Ui.Btn("Cancel", false, 30); cancel.Click += (_, _) => { _bridge.Cancel(); Render(); };
            v.Children.Add(Ui.H(10, Ui.T($"Joining {Spaced(p)} - {(_running ? "waiting for the game's menu" : "starting the game")}...", 13, Ui.AccentText), cancel));
        }
        return Ui.Card(v, 20);
    }
}
