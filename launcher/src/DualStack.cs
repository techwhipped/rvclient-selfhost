using System.Net;
using System.Net.Sockets;

namespace RVSelfHost;

/// <summary>
/// Connects with "Happy Eyeballs" (RFC 8305): IPv6 first, IPv4 250 ms later in parallel, the first one that connects
/// wins. Some networks hand out IPv6 that goes nowhere (a router, a virtual machine adapter); .NET on its own tries
/// the addresses one after another and a silent IPv6 connect uses up the whole timeout, so the launcher could not
/// reach a community that browsers reach fine. TLS and the certificate check are unchanged (same name).
/// </summary>
public static class DualStack
{
    private const int Ipv4HeadStartMs = 250;

    /// <summary>
    /// The IPv4 address this launcher last reached each host NAME on. The game gets it (RVCLIENT_HOST_OVERRIDE) so it
    /// connects to the same place, even when its own name lookup fails or differs: a Tailscale (MagicDNS) or home
    /// network name the game can't resolve, a router handing out a stale address, a DNS filter. TLS still checks the
    /// real name, so nothing is trusted that wasn't before.
    /// </summary>
    private static readonly System.Collections.Concurrent.ConcurrentDictionary<string, IPAddress> Reached = new(StringComparer.OrdinalIgnoreCase);

    /// <summary>"host=ip;host=ip" for the hosts of these URLs that were reached by name over IPv4, or "".</summary>
    public static string HostPinsFor(params string[] urls)
    {
        var pins = new List<string>();
        foreach (var u in urls)
        {
            if (!Uri.TryCreate(u, UriKind.Absolute, out var uri) || uri.HostNameType != UriHostNameType.Dns) continue;
            if (Reached.TryGetValue(uri.Host, out var ip) && !pins.Exists(p => p.StartsWith(uri.Host + "=", StringComparison.OrdinalIgnoreCase)))
                pins.Add($"{uri.Host}={ip}");
        }
        return string.Join(';', pins);
    }

    /// <summary>A handler for HttpClient / ClientWebSocket that connects with Happy Eyeballs.</summary>
    public static SocketsHttpHandler Handler() => new()
    {
        ConnectCallback = ConnectAsync,
        PooledConnectionLifetime = TimeSpan.FromMinutes(5),
    };

    public static async ValueTask<Stream> ConnectAsync(SocketsHttpConnectionContext ctx, CancellationToken ct)
    {
        var host = ctx.DnsEndPoint.Host; var port = ctx.DnsEndPoint.Port;
        var all = IPAddress.TryParse(host.Trim('[', ']'), out var literal) ? new[] { literal } : await Dns.GetHostAddressesAsync(host, ct);
        var v6 = Array.FindAll(all, a => a.AddressFamily == AddressFamily.InterNetworkV6);
        var v4 = Array.FindAll(all, a => a.AddressFamily == AddressFamily.InterNetwork);
        if (!Socket.OSSupportsIPv6) v6 = Array.Empty<IPAddress>();
        using var race = CancellationTokenSource.CreateLinkedTokenSource(ct);
        var tries = new List<Task<Socket>>();
        if (v6.Length > 0) tries.Add(ConnectInOrderAsync(v6, port, 0, race.Token));
        if (v4.Length > 0) tries.Add(ConnectInOrderAsync(v4, port, v6.Length > 0 ? Ipv4HeadStartMs : 0, race.Token));
        if (tries.Count == 0) throw new SocketException((int)SocketError.HostNotFound);
        Exception? last = null;
        while (tries.Count > 0)
        {
            var done = await Task.WhenAny(tries);
            tries.Remove(done);
            if (done.Status == TaskStatus.RanToCompletion)
            {
                race.Cancel();   // stop the other family; a socket it still gets is closed
                foreach (var t in tries) _ = t.ContinueWith(x => { if (x.Status == TaskStatus.RanToCompletion) x.Result.Dispose(); }, TaskScheduler.Default);
                if (literal == null && done.Result.RemoteEndPoint is IPEndPoint ep)
                {
                    var a = ep.Address.IsIPv4MappedToIPv6 ? ep.Address.MapToIPv4() : ep.Address;
                    if (a.AddressFamily == AddressFamily.InterNetwork) Reached[host] = a;
                    else Reached.TryRemove(host, out _);   // reached over IPv6: the game does its own lookup
                }
                return new NetworkStream(done.Result, ownsSocket: true);
            }
            last = done.Exception?.GetBaseException() ?? last;
        }
        ct.ThrowIfCancellationRequested();
        throw last ?? new SocketException((int)SocketError.HostUnreachable);
    }

    private static async Task<Socket> ConnectInOrderAsync(IPAddress[] addrs, int port, int delayMs, CancellationToken ct)
    {
        if (delayMs > 0) await Task.Delay(delayMs, ct);
        Exception? last = null;
        foreach (var a in addrs)
        {
            var s = new Socket(a.AddressFamily, SocketType.Stream, ProtocolType.Tcp) { NoDelay = true };
            try { await s.ConnectAsync(a, port, ct); return s; }
            catch (Exception ex) { s.Dispose(); last = ex; ct.ThrowIfCancellationRequested(); }
        }
        throw last ?? new SocketException((int)SocketError.HostUnreachable);
    }
}
