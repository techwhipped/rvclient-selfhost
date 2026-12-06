using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace RVSelfHost;

/// <summary>The launcher's own settings (settings.json in its folder under the user profile). Sign-in tokens are kept per
/// community and player, encrypted for the Windows user (DPAPI); on Linux / macOS the file is readable by the user only.</summary>
public sealed class Settings
{
    public string CommunityName { get; set; } = "";
    public string LauncherUrl { get; set; } = "";
    public string GameApiUrl { get; set; } = "";
    public string AdminUrl { get; set; } = "";   // set when the community runs on this PC (the host)
    public string PlayerName { get; set; } = "";
    public string GameExe { get; set; } = "";
    public bool Voice { get; set; }
    public Dictionary<string, string> Tokens { get; set; } = new();

    [JsonIgnore] public bool IsHost => AdminUrl.Length > 0;
    [JsonIgnore] public bool HasCommunity => LauncherUrl.Length > 0 && GameApiUrl.Length > 0;
    [JsonIgnore] private string TokenKey => $"{GameApiUrl.ToLowerInvariant()}|{PlayerName.ToLowerInvariant()}";

    public static string Folder
    {
        get
        {
            if (OperatingSystem.IsWindows())
                return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "rVclient-SelfHost");
            if (OperatingSystem.IsMacOS())
                return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Library", "Application Support", "rVclient-SelfHost");
            var cfg = Environment.GetEnvironmentVariable("XDG_CONFIG_HOME") is { Length: > 0 } x ? x
                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".config");
            return Path.Combine(cfg, "rvclient-selfhost");
        }
    }
    private static string FilePath => Path.Combine(Folder, "settings.json");
    private static readonly JsonSerializerOptions Json = new() { WriteIndented = true };

    public static Settings Load()
    {
        try { if (File.Exists(FilePath)) return JsonSerializer.Deserialize<Settings>(File.ReadAllText(FilePath)) ?? new(); }
        catch (Exception ex) { Log.Error($"settings unreadable, starting fresh: {ex.Message}"); }
        return new();
    }

    public void Save()
    {
        try
        {
            Directory.CreateDirectory(Folder);
            var tmp = FilePath + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(this, Json));
            if (!OperatingSystem.IsWindows()) File.SetUnixFileMode(tmp, UnixFileMode.UserRead | UnixFileMode.UserWrite);
            File.Move(tmp, FilePath, true);
        }
        catch (Exception ex) { Log.Error($"saving settings failed: {ex.Message}"); }
    }

    /// <summary>The player's new name on this community: the sign-in is kept under the name, so it moves along.</summary>
    public void RenamePlayer(string name)
    {
        if (name.Length == 0 || name == PlayerName) return;
        var old = TokenKey;
        Tokens.TryGetValue(old, out var stored);
        PlayerName = name;
        if (stored is { Length: > 0 } && TokenKey != old) { Tokens[TokenKey] = stored; Tokens.Remove(old); }
        Save();
    }

    /// <summary>No sign-in under this name, but exactly one other for this community: that one (a rename before 12-06
    /// left it behind under the old name).</summary>
    public void RecoverToken()
    {
        if (Token.Length > 0) return;
        var mine = Tokens.Keys.Where(k => k.StartsWith(GameApiUrl.ToLowerInvariant() + "|", StringComparison.Ordinal)).ToList();
        if (mine.Count != 1 || PlayerName.Length == 0) return;
        var stored = Tokens[mine[0]];
        Tokens.Remove(mine[0]);
        Tokens[TokenKey] = stored;
        Save();
    }

    [JsonIgnore] public string Token
    {
        get
        {
            if (!Tokens.TryGetValue(TokenKey, out var stored) || stored.Length == 0) return "";
            try
            {
                var raw = Convert.FromBase64String(stored);
                if (OperatingSystem.IsWindows()) raw = ProtectedData.Unprotect(raw, null, DataProtectionScope.CurrentUser);
                return Encoding.UTF8.GetString(raw);
            }
            catch { return ""; }
        }
        set
        {
            if (string.IsNullOrEmpty(value)) { Tokens.Remove(TokenKey); return; }
            var raw = Encoding.UTF8.GetBytes(value);
            if (OperatingSystem.IsWindows()) raw = ProtectedData.Protect(raw, null, DataProtectionScope.CurrentUser);
            Tokens[TokenKey] = Convert.ToBase64String(raw);
        }
    }
}

public static class Log
{
    private static readonly object Sync = new();
    private static string FilePath => Path.Combine(Settings.Folder, "launcher.log");
    public static void Info(string msg) => Write("info", msg);
    public static void Error(string msg) => Write("error", msg);
    private static void Write(string level, string msg)
    {
        try
        {
            lock (Sync)
            {
                Directory.CreateDirectory(Settings.Folder);
                var fi = new FileInfo(FilePath);
                if (fi.Exists && fi.Length > 2_000_000) File.Move(FilePath, FilePath + ".old", true);
                File.AppendAllText(FilePath, $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss}] [{level}] {msg}{Environment.NewLine}");
            }
        }
        catch { /* logging never stops the launcher */ }
    }
}
