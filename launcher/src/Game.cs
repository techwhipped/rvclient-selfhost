using System.Diagnostics;
using System.Text;

namespace RVSelfHost;

/// <summary>
/// The player's own copy of Rumbleverse: finding it, putting rVclient's game files in place, starting it.
///
/// The game folder may be shared with the official rVclient launcher, and each launcher needs ITS Client.dll there. Before
/// the game starts this launcher puts its own in place, keeping the one it found as Client.dll.official
/// (Client.dll.selfhost marks the folder meanwhile), and puts that back when the game closes. The loader files (dxgi.dll,
/// cnfg, odin*.dll) are only added when missing.
/// </summary>
public static class Game
{
    private const string Shipping = "RumbleverseClient-Win64-Shipping.exe", Root = "RumbleverseClient.exe";
    private static string Bundled => Path.Combine(AppContext.BaseDirectory, "bundled");

    /// <summary>The game's Win64 folder for a chosen exe or folder, or "" when it isn't a Rumbleverse install.</summary>
    public static string Win64For(string pick)
    {
        if (string.IsNullOrWhiteSpace(pick)) return "";
        var dir = File.Exists(pick) ? Path.GetDirectoryName(pick) ?? "" : pick;
        foreach (var d in new[] { dir, Path.Combine(dir, "Rumbleverse", "Binaries", "Win64"), Path.Combine(dir, "Binaries", "Win64") })
            if (File.Exists(Path.Combine(d, Shipping))) return d;
        return "";
    }

    public static bool Found(Settings s) => Win64For(s.GameExe).Length > 0;

    // The root exe (two folders above Win64) when it is there - what the game normally starts with.
    private static (string Exe, bool NeedsGameArg) StartExe(string win64)
    {
        var root = Path.GetFullPath(Path.Combine(win64, "..", "..", "..", Root));
        return File.Exists(root) ? (root, false) : (Path.Combine(win64, Shipping), true);
    }

    /// <summary>The player's game is running - the shipping exe from THEIR game folder (a game server on the same PC runs
    /// the same exe from another folder and doesn't count).</summary>
    public static bool IsRunning(Settings? s = null)
    {
        try
        {
            if (OperatingSystem.IsWindows())
            {
                var want = s is null ? "" : Win64For(s.GameExe);
                foreach (var p in Process.GetProcessesByName(Path.GetFileNameWithoutExtension(Shipping)))
                {
                    using (p)
                    {
                        string? file = null;
                        try { file = p.MainModule?.FileName; } catch { /* another user's / elevated process */ }
                        if (want.Length == 0) return true;
                        if (file is not null && string.Equals(Path.GetDirectoryName(file), want, StringComparison.OrdinalIgnoreCase)) return true;
                    }
                }
                return false;
            }
            // Linux / macOS (Wine): a process whose command line names the shipping exe - but not a game SERVER on the
            // same machine (they run with -nullrhi).
            foreach (var dir in Directory.EnumerateDirectories("/proc"))
            {
                if (!int.TryParse(Path.GetFileName(dir), out _)) continue;
                string cmd;
                try { cmd = File.ReadAllText(Path.Combine(dir, "cmdline")).Replace('\0', ' '); } catch { continue; }
                if (cmd.Contains(Shipping, StringComparison.OrdinalIgnoreCase) && !cmd.Contains("-nullrhi", StringComparison.OrdinalIgnoreCase)) return true;
            }
        }
        catch { }
        return false;
    }

    /// <summary>Puts this launcher's game files in place. Returns an error for the player, or null.</summary>
    public static string? Prepare(Settings s)
    {
        var win64 = Win64For(s.GameExe);
        if (win64.Length == 0) return "Rumbleverse wasn't found - pick the game in Settings.";
        try
        {
            var src = Path.Combine(Bundled, "Client.dll");
            if (!File.Exists(src)) return "This launcher is missing its game files (bundled/Client.dll) - download it again.";
            var dst = Path.Combine(win64, "Client.dll");
            var marker = dst + ".selfhost";
            if (!(File.Exists(dst) && File.ReadAllBytes(src).AsSpan().SequenceEqual(File.ReadAllBytes(dst))))
            {
                if (File.Exists(dst) && !File.Exists(marker)) File.Copy(dst, dst + ".official", true);
                File.Copy(src, dst, true);
                Log.Info("put the self-host Client.dll in place" + (File.Exists(dst + ".official") ? " (the previous one is kept as Client.dll.official)" : ""));
            }
            if (!File.Exists(marker))
                File.WriteAllText(marker, "rVclient Self-Host's Client.dll is in place. The Client.dll that was here before is Client.dll.official; " +
                    "rVclient Self-Host puts it back when the game closes.\r\n");
            foreach (var f in new[] { "dxgi.dll", "cnfg", "odin.dll", "odin_crypto.dll" })
            {
                var from = Path.Combine(Bundled, f);
                var to = Path.Combine(win64, f);
                if (File.Exists(from) && !File.Exists(to)) { File.Copy(from, to); Log.Info($"added {f} to the game folder"); }
            }
            WriteVoiceConfig(win64, s);
            return null;
        }
        catch (IOException ex) when (IsRunning(s)) { Log.Error(ex.Message); return "Rumbleverse is already running - close it first."; }
        catch (Exception ex) { Log.Error($"preparing the game failed: {ex}"); return "Couldn't put the game files in place: " + ex.Message; }
    }

    /// <summary>Puts back the Client.dll this launcher replaced, once the game is closed.</summary>
    public static void Restore(Settings s)
    {
        try
        {
            if (IsRunning(s)) return;
            var win64 = Win64For(s.GameExe);
            if (win64.Length == 0) return;
            var dst = Path.Combine(win64, "Client.dll");
            if (!File.Exists(dst + ".selfhost") || !File.Exists(dst + ".official")) return;
            File.Copy(dst + ".official", dst, true);
            File.Delete(dst + ".official");
            File.Delete(dst + ".selfhost");
            Log.Info("put the previous Client.dll back");
        }
        catch (Exception ex) { Log.Error($"putting the previous Client.dll back failed: {ex.Message}"); }
    }

    /// <summary>The community's ODIN access key (voice and text chat), from the backend at sign-in; "" = this community
    /// has none, so the game shows no chat box or voice controls.</summary>
    public static string VoiceKey { get; set; } = "";

    // The game reads RVVoiceConfig.txt from Win64\archive (or Win64). Voice on / off, the player's name and the
    // community's ODIN access key (removed when the community has none, so another community's key never lingers).
    private static void WriteVoiceConfig(string win64, Settings s)
    {
        var archived = Path.Combine(win64, "archive", "RVVoiceConfig.txt");
        var path = File.Exists(archived) || !File.Exists(Path.Combine(win64, "RVVoiceConfig.txt")) ? archived : Path.Combine(win64, "RVVoiceConfig.txt");
        var lines = File.Exists(path) ? File.ReadAllLines(path).ToList() : new List<string> { "# RVVoiceConfig.txt - created by rVclient Self-Host" };
        void SetKey(string k, string v)
        {
            var i = lines.FindIndex(l => l.StartsWith(k + "=", StringComparison.OrdinalIgnoreCase));
            if (i >= 0) lines[i] = $"{k}={v}"; else lines.Add($"{k}={v}");
        }
        SetKey("voice_enabled", s.Voice ? "1" : "0");
        if (s.PlayerName.Length > 0) SetKey("voice_player_name", s.PlayerName);
        if (VoiceKey.Length > 0) SetKey("voice_access_key", VoiceKey);
        else lines.RemoveAll(l => l.StartsWith("voice_access_key=", StringComparison.OrdinalIgnoreCase));
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllLines(path, lines, new UTF8Encoding(false));
    }

    /// <summary>Starts the game for the signed-in player. Returns an error for the player, or null.</summary>
    public static string? Start(Settings s, string name, string token, string hostKey = "")
    {
        var win64 = Win64For(s.GameExe);
        if (win64.Length == 0) return "Rumbleverse wasn't found - pick the game in Settings.";
        if (IsRunning(s)) return "Rumbleverse is already running.";
        if (Prepare(s) is { } err) return err;
        var (exe, needsGameArg) = StartExe(win64);
        var args = new List<string>();
        if (needsGameArg) args.Add("Rumbleverse");
        args.Add("-RVNativeBackend=1");
        args.Add("-RVGuestName64=" + Convert.ToBase64String(Encoding.UTF8.GetBytes(name)));
        args.Add("-RVGuestName=" + name.Replace("\"", ""));
        args.Add("-RVCozmoUrl=" + s.GameApiUrl);
        args.Add("-RVLauncherUrl=" + s.LauncherUrl);
        args.Add("-RVBridgePipe=" + GameBridge.PipeName);   // this launcher's own line to the game (GameBridge)
        args.Add("-RVBridgePort=" + GameBridge.Port);
        // Host tools: the debug console (~) for the community's hosts only. The game shows the key to the server, which then
        // allows this player's admin / debug commands; anyone else's are dropped there whatever their game does.
        var host = hostKey.Length > 0;
        if (host) args.Add("-RVDevConsole");
        try
        {
            var psi = Platform.GameStartInfo(exe, args);
            psi.UseShellExecute = false;
            if (token.Length > 0) psi.Environment["RVCLIENT_LOGIN_TOKEN"] = token;   // the game signs in as this account
            if (host) psi.Environment["RVCLIENT_HOST_KEY"] = hostKey;   // not on the command line: other programs can read that
            // The game connects to the address this launcher reached the community on (see DualStack.HostPinsFor).
            var pins = DualStack.HostPinsFor(s.GameApiUrl, s.LauncherUrl);
            if (pins.Length > 0) { psi.Environment["RVCLIENT_HOST_OVERRIDE"] = pins; Log.Info($"the game uses the addresses this launcher reached: {pins}"); }
            Log.Info($"starting {psi.FileName} {string.Join(' ', args)}");
            Process.Start(psi);
            return null;
        }
        catch (Exception ex) { Log.Error($"starting the game failed: {ex}"); return "The game didn't start: " + ex.Message; }
    }
}

/// <summary>How the game starts on each system. Windows: directly. Linux / macOS: through the Wine setup the regular
/// rVclient installer made (its linux.conf / mac.conf).</summary>
public static class Platform
{
    public static string Name => OperatingSystem.IsWindows() ? "Windows" : OperatingSystem.IsMacOS() ? "macOS" : "Linux";

    private static string ConfPath => OperatingSystem.IsMacOS()
        ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Library", "Application Support", "rvclient", "mac.conf")
        : Path.Combine(Environment.GetEnvironmentVariable("XDG_CONFIG_HOME") is { Length: > 0 } x ? x
            : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".config"), "rvclient", "linux.conf");

    /// <summary>KEY=value lines (values may be shell-quoted by the setup script).</summary>
    public static Dictionary<string, string> ReadConf()
    {
        var d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            foreach (var line in File.ReadAllLines(ConfPath))
            {
                var i = line.IndexOf('=');
                if (i <= 0 || line.TrimStart().StartsWith('#')) continue;
                var v = line[(i + 1)..].Trim();
                if (v.Length >= 2 && (v[0] == '\'' && v[^1] == '\'' || v[0] == '"' && v[^1] == '"')) v = v[1..^1];
                else v = v.Replace("\\ ", " ");
                d[line[..i].Trim()] = v;
            }
        }
        catch { }
        return d;
    }

    /// <summary>Linux / macOS: the game the rVclient setup installed, to offer as the default.</summary>
    public static string SetupGame() => OperatingSystem.IsWindows() ? "" : ReadConf().GetValueOrDefault("GAME", "");

    public static ProcessStartInfo GameStartInfo(string exe, List<string> args)
    {
        if (OperatingSystem.IsWindows())
        {
            var w = new ProcessStartInfo(exe) { WorkingDirectory = Path.GetDirectoryName(exe) ?? "" };
            foreach (var a in args) w.ArgumentList.Add(a);
            return w;
        }
        var conf = ReadConf();
        string runner = OperatingSystem.IsMacOS() ? conf.GetValueOrDefault("WINE", "wine") : conf.GetValueOrDefault("UMU", "umu-run");
        var psi = new ProcessStartInfo(runner) { WorkingDirectory = Path.GetDirectoryName(exe) ?? "" };
        psi.ArgumentList.Add(exe);
        foreach (var a in args) psi.ArgumentList.Add(a);
        if (conf.GetValueOrDefault("PREFIX", "") is { Length: > 0 } prefix) psi.Environment["WINEPREFIX"] = prefix;
        psi.Environment["WINEDLLOVERRIDES"] = "dxgi=n,b";   // rVclient's loader
        if (!OperatingSystem.IsMacOS())
        {
            psi.Environment["GAMEID"] = "umu-default";
            psi.Environment["PROTONPATH"] = Environment.GetEnvironmentVariable("PROTONPATH") ?? "GE-Proton";
            psi.Environment["STORE"] = "none";
        }
        return psi;
    }
}
