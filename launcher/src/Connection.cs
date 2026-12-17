using System.Net.WebSockets;
using System.Text;
using System.Text.Json;

namespace RVSelfHost;

public enum LinkState { Offline, Connecting, NeedsAccount, SignedIn }

public sealed record Friend(int Id, string Name, bool Online);
public sealed record NewsItem(string Title, string Message, string Priority);
public sealed record ServerInfo(string Name, string Status, int Players, bool InMatch, bool LobbyOpen, string Region, string[] Modes, string Ip, int Port);

public sealed record CustomMode(string Id, string Label, int TeamSize);
public sealed record CustomMatch(string Code, string Label, string State, int Players, int MaxPlayers, int Bots, string Mode);
/// <summary>Custom matches on this community. State: none (no server for them), off, offline, busy, ready.</summary>
public sealed record CustomInfo(string State, List<CustomMode> Modes, int MaxPlayers, int Bots, CustomMatch? Mine);

/// <summary>
/// The connection to the community's launcher service: JSON messages with a "type", protocol 2 (the server says hello
/// first). Accounts (register / login with the token this PC got), friends, news and the server list.
/// Events are raised on the connection's own thread - the UI posts them to its thread.
/// </summary>
public sealed class Connection
{
    private readonly Settings _s;
    private ClientWebSocket? _ws;
    private CancellationTokenSource? _cts;
    private readonly SemaphoreSlim _send = new(1, 1);
    private int _attempt;

    public LinkState State { get; private set; } = LinkState.Offline;
    public string Error { get; private set; } = "";
    public string Name { get; private set; } = "";
    /// <summary>Host tools (backend host-keys.mjs): this account's host key for the game it starts, or "". Memory only - never saved.</summary>
    public string HostKey { get; private set; } = "";
    public List<Friend> Friends { get; private set; } = new();
    public List<Friend> Requests { get; private set; } = new();
    public List<NewsItem> News { get; private set; } = new();
    public List<ServerInfo> Servers { get; private set; } = new();

    /// <summary>Null: this community's backend has no custom matches (or hasn't answered yet).</summary>
    public CustomInfo? Custom { get; private set; }
    public string CustomError { get; set; } = "";
    public event Action<string, string>? CustomCreated;   // code, mode

    public event Action? Changed;
    public event Action<string>? Notice;   // short messages for the player ("Friend request sent")
    /// <summary>Console access changed on the admin page: the new host key, or "" when it was taken away.</summary>
    public event Action<string>? HostKeyChanged;

    public Connection(Settings s) => _s = s;

    public void Start()
    {
        Stop();
        _cts = new CancellationTokenSource();
        _ = Task.Run(() => RunAsync(_cts.Token));
    }

    public void Stop()
    {
        try { _cts?.Cancel(); } catch { }
        try { _ws?.Abort(); } catch { }
        _ws = null;
        Custom = null; CustomError = "";   // the next community may not have them
        Set(LinkState.Offline, "");
    }

    private void Set(LinkState st, string error)
    {
        State = st;
        Error = error;
        Changed?.Invoke();
    }

    private async Task RunAsync(CancellationToken ct)
    {
        while (!ct.IsCancellationRequested)
        {
            if (!Uri.TryCreate(_s.LauncherUrl, UriKind.Absolute, out var uri) || !Community.PlainWsAllowed(uri, _s.GameApiUrl))
            {
                Set(LinkState.Offline, "The community's launcher address must use wss:// (a secure connection).");
                return;
            }
            Set(LinkState.Connecting, "");
            try
            {
                using var ws = new ClientWebSocket();
                ws.Options.KeepAliveInterval = TimeSpan.FromSeconds(25);
                using (var t = CancellationTokenSource.CreateLinkedTokenSource(ct)) { t.CancelAfter(TimeSpan.FromSeconds(10)); using var invoker = new HttpMessageInvoker(DualStack.Handler()); await ws.ConnectAsync(uri, invoker, t.Token); }
                _ws = ws;
                _attempt = 0;
                await ReceiveLoopAsync(ws, ct);
            }
            catch (Exception ex) when (!ct.IsCancellationRequested) { Log.Info($"launcher service: {ex.Message}"); }
            _ws = null;
            if (ct.IsCancellationRequested) return;
            if (State != LinkState.NeedsAccount) Set(LinkState.Offline, "Can't reach the community - trying again...");
            var wait = Math.Min(30, 2 + _attempt++ * 3);
            try { await Task.Delay(TimeSpan.FromSeconds(wait), ct); } catch { return; }
        }
    }

    private async Task ReceiveLoopAsync(ClientWebSocket ws, CancellationToken ct)
    {
        var buf = new byte[64 * 1024];
        var poll = Task.CompletedTask;
        while (ws.State == WebSocketState.Open && !ct.IsCancellationRequested)
        {
            using var ms = new MemoryStream();
            WebSocketReceiveResult r;
            do
            {
                r = await ws.ReceiveAsync(buf, ct);
                if (r.MessageType == WebSocketMessageType.Close) return;
                ms.Write(buf, 0, r.Count);
                if (ms.Length > 512 * 1024) throw new InvalidOperationException("message too large");
            } while (!r.EndOfMessage);
            try { Handle(JsonDocument.Parse(ms.ToArray()).RootElement); }
            catch (JsonException) { /* not JSON - ignored */ }
        }
    }

    private static string Str(JsonElement e, string k) => e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";
    private static int Int(JsonElement e, string k) => e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt32(out var i) ? i : 0;
    private static bool Bool(JsonElement e, string k) => e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.True;
    private static IEnumerable<JsonElement> Arr(JsonElement e, string k) => e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Array ? v.EnumerateArray() : Enumerable.Empty<JsonElement>();

    private void Handle(JsonElement m)
    {
        switch (Str(m, "type"))
        {
            case "hello":
                _s.RecoverToken();
                var token = _s.Token;
                if (_s.PlayerName.Length > 0 && token.Length > 0) _ = SendAsync(new { type = "login", username = _s.PlayerName, token });
                else Set(LinkState.NeedsAccount, "");
                break;
            case "register_ok":
            case "login_ok":
                Name = Str(m, "username");
                HostKey = Str(m, "hostKey");   // only a host's account gets one
                Game.VoiceKey = Str(m, "voiceKey");   // the community's ODIN key, "" = none (no chat box / voice)
                HostKeyChanged?.Invoke(HostKey);
                if (Str(m, "token") is { Length: > 0 } t) { _s.PlayerName = Name; _s.Token = t; _s.Save(); }
                else _s.RenamePlayer(Name);   // renamed since this launcher last signed in
                Set(LinkState.SignedIn, "");
                _ = SendAsync(new { type = "get_news" });
                _ = SendAsync(new { type = "get_server_status" });
                _ = RefreshCustomAsync();
                break;
            case "host_tools":
                HostKey = Str(m, "hostKey");
                Log.Info(HostKey.Length > 0 ? "console access given on this community" : "console access taken away on this community");
                HostKeyChanged?.Invoke(HostKey);
                break;
            case "register_error":
                Set(LinkState.NeedsAccount, Str(m, "error"));
                break;
            case "login_unknown":
                // This community no longer knows the name (its data was reset): a new account is needed.
                _s.Token = ""; _s.Save();
                Set(LinkState.NeedsAccount, "This community doesn't know your account any more - pick a name to make a new one.");
                break;
            case "auth_error":
                Set(LinkState.NeedsAccount, Str(m, "error"));
                break;
            case "force_disconnect":
                Set(LinkState.Offline, Str(m, "reason") is { Length: > 0 } why ? why : "The community signed you out.");
                _cts?.Cancel();
                break;
            case "friends_list":
                Friends = Arr(m, "friends").Select(f => new Friend(Int(f, "id"), Str(f, "username"), Bool(f, "online"))).OrderByDescending(f => f.Online).ThenBy(f => f.Name).ToList();
                Changed?.Invoke();
                break;
            case "pending_requests":
                Requests = Arr(m, "requests").Select(f => new Friend(Int(f, "id"), Str(f, "username"), false)).ToList();
                Changed?.Invoke();
                break;
            case "friend_status":
                var id = Int(m, "id");
                Friends = Friends.Select(f => f.Id == id ? f with { Online = Bool(m, "online") } : f).OrderByDescending(f => f.Online).ThenBy(f => f.Name).ToList();
                Changed?.Invoke();
                break;
            case "friend_request_sent": Notice?.Invoke($"Friend request sent to {Str(m, "username")}"); break;
            case "friend_accepted": Notice?.Invoke($"You and {Str(m, "username")} are friends now"); _ = SendAsync(new { type = "get_friends" }); break;
            case "friend_removed": _ = SendAsync(new { type = "get_friends" }); break;
            case "username_changed": Name = Str(m, "username"); _s.RenamePlayer(Name); Notice?.Invoke($"Your name is now {Name}"); Changed?.Invoke(); break;
            case "username_change_error": Notice?.Invoke(Str(m, "error")); break;
            case "news":
                News = Arr(m, "items").Select(n => new NewsItem(Str(n, "title"), Str(n, "message"), Str(n, "priority")))
                    .OrderBy(n => n.Priority == "ESNP_High" ? 0 : n.Priority == "ESNP_Low" ? 2 : 1).ToList();
                Changed?.Invoke();
                break;
            case "server_status":
                Servers = Arr(m, "servers").Select(s => new ServerInfo(Str(s, "label") is { Length: > 0 } l ? l : Str(s, "name"), Str(s, "status"), Int(s, "players"),
                    Bool(s, "in_match"), Bool(s, "lobby_open"), Str(s, "region_name") is { Length: > 0 } rn ? rn : Str(s, "region"),
                    Arr(s, "configs").Select(c => c.GetString() ?? "").ToArray(), Str(s, "ip"), Int(s, "port"))).ToList();
                _ = Pinger.RefreshAsync(Servers.Select(x => x.Ip)).ContinueWith(_ => Changed?.Invoke());
                Changed?.Invoke();
                break;
            case "custom":
                var mine = m.TryGetProperty("mine", out var mm) && mm.ValueKind == JsonValueKind.Object
                    ? new CustomMatch(Str(mm, "code"), Str(mm, "label"), Str(mm, "state"), Int(mm, "players"), Int(mm, "maxPlayers"), Int(mm, "bots"), Str(mm, "mode")) : null;
                m.TryGetProperty("defaults", out var d);
                var had = Custom;
                Custom = new CustomInfo(Str(m, "state"), Arr(m, "modes").Select(x => new CustomMode(Str(x, "id"), Str(x, "label"), Int(x, "teamSize"))).ToList(),
                    d.ValueKind == JsonValueKind.Object ? Int(d, "maxPlayers") : 40, d.ValueKind == JsonValueKind.Object ? Int(d, "bots") : 0, mine);
                if (had is null || had.State != Custom.State || had.Mine != Custom.Mine || !had.Modes.SequenceEqual(Custom.Modes)) Changed?.Invoke();
                break;
            case "custom_created": CustomError = ""; CustomCreated?.Invoke(Str(m, "code"), Str(m, "mode")); break;
            case "custom_error": CustomError = Str(m, "error"); Changed?.Invoke(); break;
            case "error":
                if (Str(m, "error") is { Length: > 0 } e && e != "Unavailable") Notice?.Invoke(e);
                break;
        }
    }

    public async Task SendAsync(object msg)
    {
        var ws = _ws;
        if (ws is null || ws.State != WebSocketState.Open) return;
        var bytes = Encoding.UTF8.GetBytes(JsonSerializer.Serialize(msg));
        await _send.WaitAsync();
        try { await ws.SendAsync(bytes, WebSocketMessageType.Text, true, CancellationToken.None); }
        catch (Exception ex) { Log.Info($"send failed: {ex.Message}"); }
        finally { _send.Release(); }
    }

    public Task CreateAccountAsync(string name) { Error = ""; return SendAsync(new { type = "register", username = name.Trim() }); }
    public Task AddFriendAsync(string name) => SendAsync(new { type = "send_friend_request", username = name.Trim() });
    public Task AcceptAsync(int id) => SendAsync(new { type = "accept_friend_request", id });
    public Task DeclineAsync(int id) => SendAsync(new { type = "decline_friend_request", id });
    public Task RemoveFriendAsync(int id) => SendAsync(new { type = "remove_friend", id });
    public Task RefreshServersAsync() => SendAsync(new { type = "get_server_status" });
    public Task RefreshCustomAsync() => SendAsync(new { type = "get_custom" });
    public Task CreateCustomAsync(string mode, string code, int maxPlayers, int bots, int countdown) { CustomError = ""; return SendAsync(new { type = "custom_create", mode, code, maxPlayers, bots, countdown }); }
    public Task RefreshNewsAsync() => SendAsync(new { type = "get_news" });
    public Task RenameAsync(string name) => SendAsync(new { type = "change_username", username = name.Trim() });
}
