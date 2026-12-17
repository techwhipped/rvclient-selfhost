using System.IO.Pipes;
using System.Net.Sockets;
using System.Text;

namespace RVSelfHost;

/// <summary>
/// The line to the running game (Client.dll listens): how "Create" and "Join" on the Custom match page start matchmaking
/// in the game. Windows: a named pipe. Linux / macOS: Wine's pipes can't be reached from outside, so a local port.
/// Both have their own name here, so the official launcher and this one never talk to each other's game.
/// </summary>
public sealed class GameBridge
{
    public const string PipeName = "rvclient-selfhost-bridge";
    public const int Port = 47827;
    private const int RetryMs = 95_000, MaxTries = 3;   // the game itself keeps trying for 90 s while its menu loads

    private readonly object _lock = new();
    private string _line = "", _code = "";
    private string _hostKey = "";     // console access for the running game (HOSTTOOLS line)
    private bool _hostDirty, _hostSet;   // nothing is sent until the launcher has signed in and set it
    private int _tries;
    private DateTime _sentAt;

    /// <summary>The game took (true) or never took (false) the request for this code.</summary>
    public event Action<string, bool>? Result;

    public string PendingCode { get { lock (_lock) return _line.Length > 0 ? _code : ""; } }

    public void Start() => _ = Task.Run(LoopAsync);

    /// <summary>Join the custom match with this code as soon as the game is at its menu.</summary>
    public void JoinMatch(string code, string mode)
    {
        lock (_lock) { _code = code; _line = $"CUSTOMMATCH|join|{mode}|{code}"; _tries = 0; _sentAt = default; }
    }

    public void Cancel() { lock (_lock) _line = ""; }

    /// <summary>Console access for the running game: a host key turns its console on, "" turns it off at once.
    /// Sent now and again whenever the game reconnects.</summary>
    public void SetHostKey(string key) { lock (_lock) { _hostKey = key ?? ""; _hostDirty = true; _hostSet = true; } }

    private async Task LoopAsync()
    {
        while (true)
        {
            try
            {
                await using var s = await OpenAsync();
                if (s is not null) { Log.Info("game bridge: connected"); await TalkAsync(s); Log.Info("game bridge: closed"); }
            }
            catch (Exception ex) { Log.Info($"game bridge: {ex.Message}"); }
            lock (_lock) { _sentAt = default; _hostDirty = true; }   // a new game hasn't been told yet
            await Task.Delay(2000);
        }
    }

    private static async Task<Stream?> OpenAsync()
    {
        try
        {
            if (OperatingSystem.IsWindows())
            {
                var p = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
                try { await p.ConnectAsync(200); return p; } catch { p.Dispose(); return null; }
            }
            var c = new TcpClient();
            try { await c.ConnectAsync("127.0.0.1", Port); return c.GetStream(); } catch { c.Dispose(); return null; }
        }
        catch { return null; }
    }

    private async Task TalkAsync(Stream s)
    {
        using var stop = new CancellationTokenSource();
        var read = ReadAsync(s, stop.Token);
        while (!read.IsCompleted)
        {
            string send = "", gaveUp = "";
            lock (_lock)
                if (_line.Length > 0 && (DateTime.UtcNow - _sentAt).TotalMilliseconds > RetryMs)
                {
                    if (_tries++ >= MaxTries) { gaveUp = _code; _line = ""; }
                    else { send = _line; _sentAt = DateTime.UtcNow; }
                }
            if (gaveUp.Length > 0) Result?.Invoke(gaveUp, false);
            string host = "";
            lock (_lock) if (_hostDirty && _hostSet) { _hostDirty = false; host = "HOSTTOOLS|" + (_hostKey.Length > 0 ? _hostKey : "-"); }
            if (host.Length > 0) { await s.WriteAsync(Encoding.UTF8.GetBytes(host + "\n")); await s.FlushAsync(); }
            if (send.Length > 0) { Log.Info("game bridge: asking the game to join the custom match"); await s.WriteAsync(Encoding.UTF8.GetBytes(send + "\n")); await s.FlushAsync(); }
            await Task.WhenAny(read, Task.Delay(500));
        }
        stop.Cancel();
        await read;
    }

    private async Task ReadAsync(Stream s, CancellationToken ct)
    {
        var buf = new byte[8192];
        var pending = new StringBuilder();
        while (true)
        {
            var n = await s.ReadAsync(buf, ct);
            if (n == 0) return;
            pending.Append(Encoding.UTF8.GetString(buf, 0, n));
            var text = pending.ToString();
            var end = text.LastIndexOf('\n');
            if (end < 0) { if (pending.Length > 256 * 1024) pending.Clear(); continue; }
            pending.Clear().Append(text[(end + 1)..]);
            foreach (var line in text[..end].Split('\n')) Handle(line.TrimEnd('\r'));
        }
    }

    private void Handle(string line)
    {
        var f = line.Split('|');
        // CUSTOMMATCH_RESULT|<create|join>|<code>|<1 taken / 0 not yet> - a 0 is repeated while the game loads its menu
        if (f.Length < 4 || f[0] != "CUSTOMMATCH_RESULT" || f[3] != "1") return;
        lock (_lock) { if (f[2] != _code) return; _line = ""; }
        Result?.Invoke(f[2], true);
    }
}
