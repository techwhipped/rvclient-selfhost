using System.Net.NetworkInformation;
using System.Runtime.InteropServices;

namespace RVSelfHost;

/// <summary>This PC's live numbers for the host's System Overview: CPU use, memory, network throughput, uptime.
/// Windows: GetSystemTimes / GlobalMemoryStatusEx; Linux: /proc. Each sample keeps a short history for the sparklines.</summary>
public sealed class SystemStats
{
    public double? CpuPct { get; private set; }
    public double MemUsedGb { get; private set; }
    public double MemTotalGb { get; private set; }
    public double? NetMbps { get; private set; }
    public TimeSpan Uptime => TimeSpan.FromMilliseconds(Environment.TickCount64);
    public readonly Queue<double> CpuHistory = new(), MemHistory = new(), NetHistory = new();

    private (ulong idle, ulong total)? _cpuPrev;
    private (long bytes, DateTime at)? _netPrev;

    public void Sample()
    {
        try { var c = ReadCpu(); if (_cpuPrev is { } p && c.total > p.total) CpuPct = 100.0 * (1 - (double)(c.idle - p.idle) / (c.total - p.total)); _cpuPrev = c; } catch { }
        try { (MemUsedGb, MemTotalGb) = ReadMem(); } catch { }
        try
        {
            long bytes = 0;
            foreach (var n in NetworkInterface.GetAllNetworkInterfaces())
                if (n.OperationalStatus == OperationalStatus.Up && n.NetworkInterfaceType != NetworkInterfaceType.Loopback)
                { var s = n.GetIPStatistics(); bytes += s.BytesReceived + s.BytesSent; }
            var now = DateTime.UtcNow;
            if (_netPrev is { } q && bytes >= q.bytes) NetMbps = (bytes - q.bytes) * 8 / 1_000_000.0 / Math.Max(0.5, (now - q.at).TotalSeconds);
            _netPrev = (bytes, now);
        }
        catch { }
        Push(CpuHistory, CpuPct ?? 0); Push(MemHistory, MemTotalGb > 0 ? MemUsedGb / MemTotalGb * 100 : 0); Push(NetHistory, NetMbps ?? 0);
    }

    private static void Push(Queue<double> q, double v) { q.Enqueue(v); while (q.Count > 30) q.Dequeue(); }

    private static (ulong idle, ulong total) ReadCpu()
    {
        if (OperatingSystem.IsWindows())
        {
            GetSystemTimes(out var idle, out var kernel, out var user);   // kernel includes idle
            return ((ulong)idle, (ulong)kernel + (ulong)user);
        }
        var f = File.ReadLines("/proc/stat").First().Split(' ', StringSplitOptions.RemoveEmptyEntries).Skip(1).Select(ulong.Parse).ToArray();
        return (f[3] + (f.Length > 4 ? f[4] : 0), f.Aggregate(0UL, (a, b) => a + b));
    }

    private static (double used, double total) ReadMem()
    {
        if (OperatingSystem.IsWindows())
        {
            var m = new MEMORYSTATUSEX { dwLength = (uint)Marshal.SizeOf<MEMORYSTATUSEX>() };
            GlobalMemoryStatusEx(ref m);
            return ((m.ullTotalPhys - m.ullAvailPhys) / 1073741824.0, m.ullTotalPhys / 1073741824.0);
        }
        var kv = File.ReadLines("/proc/meminfo").Select(l => l.Split(':')).Where(p => p.Length == 2)
            .ToDictionary(p => p[0], p => double.Parse(p[1].Trim().Split(' ')[0]) / 1048576.0);
        var total = kv.GetValueOrDefault("MemTotal");
        return (total - kv.GetValueOrDefault("MemAvailable"), total);
    }

    [DllImport("kernel32.dll")] private static extern bool GetSystemTimes(out long idle, out long kernel, out long user);
    [DllImport("kernel32.dll")] private static extern bool GlobalMemoryStatusEx(ref MEMORYSTATUSEX m);
    [StructLayout(LayoutKind.Sequential)]
    private struct MEMORYSTATUSEX
    {
        public uint dwLength, dwMemoryLoad;
        public ulong ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile, ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual;
    }
}

/// <summary>Round-trip time to each game server's address (ICMP; "-" when it doesn't answer pings).</summary>
public static class Pinger
{
    private static readonly Dictionary<string, (long? ms, DateTime at)> Cache = new();

    public static long? Get(string ip) { lock (Cache) return Cache.TryGetValue(ip, out var v) ? v.ms : null; }

    public static async Task RefreshAsync(IEnumerable<string> ips)
    {
        foreach (var ip in ips.Distinct().Where(i => i.Length > 0))
        {
            lock (Cache) if (Cache.TryGetValue(ip, out var v) && DateTime.UtcNow - v.at < TimeSpan.FromSeconds(20)) continue;
            long? ms = null;
            try { using var p = new Ping(); var r = await p.SendPingAsync(ip, 1000); if (r.Status == IPStatus.Success) ms = r.RoundtripTime; } catch { }
            lock (Cache) Cache[ip] = (ms, DateTime.UtcNow);
        }
    }
}
