using System.Text.Json;
using System.Text.RegularExpressions;

namespace RVSelfHost;

/// <summary>Finding a community from what the player typed or the link its host shared. The community's backend answers
/// GET &lt;address&gt;/selfhost.json with { "app": "rvclient-selfhost", "name", "launcherUrl", "gameApiUrl" }.</summary>
public static class Community
{
    public const string LinkScheme = "rvclient-selfhost";
    /// <summary>AdminUrl: the community's admin panel - only given when the backend runs on this PC (the host).</summary>
    public sealed record Info(string Name, string LauncherUrl, string GameApiUrl, string AdminUrl = "");

    /// <summary>The address in a rvclient-selfhost://connect/&lt;address&gt; link, or "".</summary>
    public static string AddressFromLink(string? arg)
    {
        var s = (arg ?? "").Trim().Trim('"');
        var prefix = LinkScheme + "://connect/";
        if (!s.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)) return "";
        s = Uri.UnescapeDataString(s[prefix.Length..]).Trim().TrimEnd('/');
        return s.Length is > 0 and <= 200 && !s.Contains(' ') ? s : "";
    }

    public static string HostOf(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) ? u.Host : "";

    /// <summary>The official rVclient service: this launcher never connects to it.</summary>
    public static bool IsOfficial(string host)
    {
        host = (host ?? "").Trim().TrimEnd('.').ToLowerInvariant();
        return host == "rvclient.com" || host.EndsWith(".rvclient.com", StringComparison.Ordinal);
    }

    private static bool LauncherUrlOk(string u) =>
        Uri.TryCreate(u, UriKind.Absolute, out var x) && (x.Scheme == "ws" || x.Scheme == "wss") && !IsOfficial(x.Host);

    // The game takes at most 35 characters for its backend address.
    private static bool GameApiUrlOk(string u) =>
        u.Length <= 35 && Uri.TryCreate(u, UriKind.Absolute, out var x) && (x.Scheme == "http" || x.Scheme == "https") && !IsOfficial(x.Host);

    // A full http(s) address as it is; a bare host[:port] over https first, then http on that port (or 9977).
    private static IEnumerable<string> Candidates(string input)
    {
        input = input.Trim().TrimEnd('/');
        if (Regex.IsMatch(input, "^https?://", RegexOptions.IgnoreCase)) { yield return input; yield break; }
        if (Regex.IsMatch(input, @":\d{1,5}$")) { yield return "http://" + input; yield return "https://" + input; yield break; }
        yield return "https://" + input;
        yield return "http://" + input + ":9977";
    }

    public static async Task<Info> FindAsync(string input, CancellationToken ct = default)
    {
        input = (input ?? "").Trim();
        if (AddressFromLink(input) is { Length: > 0 } linked) input = linked;
        if (input.Length == 0) throw new InvalidOperationException("Type the community's address.");
        if (!Regex.IsMatch(input, @"^(https?://)?[A-Za-z0-9.\-\[\]:]{1,200}/?$"))
            throw new InvalidOperationException("That doesn't look like an address - something like play.example.com or 203.0.113.10:9977.");
        using var http = new HttpClient(DualStack.Handler()) { Timeout = TimeSpan.FromSeconds(6) };
        string why = "";
        foreach (var baseUrl in Candidates(input))
        {
            if (!Uri.TryCreate(baseUrl, UriKind.Absolute, out var b)) continue;
            if (IsOfficial(b.Host)) throw new InvalidOperationException("That is the official rVclient service - play it with the official rVclient launcher.");
            try
            {
                using var r = await http.GetAsync(baseUrl + "/selfhost.json", ct);
                if (!r.IsSuccessStatusCode) { why = $"{b.Host} answered {(int)r.StatusCode}"; continue; }
                using var doc = JsonDocument.Parse(await r.Content.ReadAsStringAsync(ct));
                var root = doc.RootElement;
                string Str(string k) => root.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String ? (v.GetString() ?? "").Trim() : "";
                if (Str("app") != "rvclient-selfhost") { why = $"{b.Host} is not an rVclient community"; continue; }
                var admin = Str("adminUrl");
                var info = new Info(Str("name"), Str("launcherUrl").TrimEnd('/'), Str("gameApiUrl").TrimEnd('/'),
                    Uri.TryCreate(admin, UriKind.Absolute, out var au) && au.IsLoopback && au.Scheme == "http" ? admin : "");
                if (!LauncherUrlOk(info.LauncherUrl)) throw new InvalidOperationException("The community's launcher address isn't usable (it must be ws:// or wss://).");
                if (!GameApiUrlOk(info.GameApiUrl)) throw new InvalidOperationException("The community's game address isn't usable (http(s)://, at most 35 characters).");
                return info with { Name = info.Name.Length is > 0 and <= 48 ? info.Name : HostOf(info.GameApiUrl) };
            }
            catch (InvalidOperationException) { throw; }
            catch (Exception ex) when (ex is HttpRequestException or TaskCanceledException or JsonException) { why = ex.Message; }
        }
        throw new InvalidOperationException($"Couldn't reach a community at {input}" + (why.Length > 0 ? $" ({why})." : "."));
    }

    /// <summary>A community backend already running on this PC (testing locally): the reference backend's default game
    /// port, then the one its local test setup uses. Null when none answers within a second or so.</summary>
    public static async Task<Info?> FindLocalAsync()
    {
        foreach (var port in new[] { 9977, 29977 })
        {
            using var cts = new CancellationTokenSource(TimeSpan.FromMilliseconds(1200));
            try { return await FindAsync("http://127.0.0.1:" + port, cts.Token); }
            catch { /* nothing there */ }
        }
        return null;
    }

    /// <summary>ws:// only to private / loopback addresses or the game API's own host; anything else must be wss://.</summary>
    public static bool PlainWsAllowed(Uri launcher, string gameApiUrl)
    {
        if (launcher.Scheme == "wss") return true;
        var h = launcher.Host;
        if (string.Equals(h, HostOf(gameApiUrl), StringComparison.OrdinalIgnoreCase)) return true;
        if (h == "localhost") return true;
        if (!System.Net.IPAddress.TryParse(h, out var ip)) return false;
        if (System.Net.IPAddress.IsLoopback(ip)) return true;
        var b = ip.GetAddressBytes();
        return b.Length == 4 && (b[0] == 10 || (b[0] == 172 && b[1] >= 16 && b[1] <= 31) || (b[0] == 192 && b[1] == 168) || (b[0] == 100 && b[1] >= 64 && b[1] <= 127));
    }
}
