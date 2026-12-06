using System.Diagnostics;
using System.IO.Pipes;
using System.Text;
using Avalonia;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Fonts.Inter;
using Avalonia.Styling;
using Avalonia.Themes.Fluent;
using Avalonia.Threading;

namespace RVSelfHost;

internal static class Program
{
    public const string Version = "1.0.0";
    private const string PipeName = "rvclient-selfhost-ui";

    /// <summary>The address from a rvclient-selfhost://connect/ link the launcher was opened with ("" otherwise).</summary>
    public static string StartLink { get; private set; } = "";

    [STAThread]
    public static int Main(string[] args)
    {
        StartLink = args.Select(Community.AddressFromLink).FirstOrDefault(a => a.Length > 0) ?? "";
        // One window at a time: a second start (or a link click) goes to the open one.
        if (HandOff(StartLink.Length > 0 ? "connect:" + StartLink : "show")) return 0;
        _ = Task.Run(Listen);
        Links.Register();
        AppBuilder.Configure<App>().UsePlatformDetect().WithInterFont().LogToTrace().StartWithClassicDesktopLifetime(args);
        return 0;
    }

    private static bool HandOff(string msg)
    {
        try
        {
            using var c = new NamedPipeClientStream(".", PipeName, PipeDirection.Out);
            c.Connect(300);
            var b = Encoding.UTF8.GetBytes(msg);
            c.Write(b, 0, b.Length);
            return true;
        }
        catch { return false; }
    }

    private static async Task Listen()
    {
        while (true)
        {
            try
            {
                using var s = new NamedPipeServerStream(PipeName, PipeDirection.In, 1);
                await s.WaitForConnectionAsync();
                var buf = new byte[512];
                var n = await s.ReadAsync(buf);
                var msg = Encoding.UTF8.GetString(buf, 0, n).Trim();
                Dispatcher.UIThread.Post(() => App.Window?.OnHandOff(msg));
            }
            catch { await Task.Delay(1000); }
        }
    }
}

public sealed class App : Application
{
    public static MainWindow? Window { get; private set; }

    public override void Initialize()
    {
        Styles.Add(new FluentTheme());
        RequestedThemeVariant = ThemeVariant.Dark;
    }

    public override void OnFrameworkInitializationCompleted()
    {
        AppDomain.CurrentDomain.UnhandledException += (_, e) => Log.Error("unhandled: " + e.ExceptionObject);
        TaskScheduler.UnobservedTaskException += (_, e) => { Log.Error("unobserved: " + e.Exception.Message); e.SetObserved(); };
        Log.Info($"rVclient Self-Host {Program.Version} started on {Platform.Name}");
        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime d) d.MainWindow = Window = new MainWindow();
        base.OnFrameworkInitializationCompleted();
    }
}

/// <summary>Registers rvclient-selfhost:// so a community's invite link opens this launcher (Windows: the user's registry;
/// Linux: a desktop entry). macOS reads it from the app bundle.</summary>
internal static class Links
{
    public static void Register()
    {
        try
        {
            var exe = Environment.ProcessPath ?? "";
            if (exe.Length == 0) return;
            if (OperatingSystem.IsWindows())
            {
                using var k = Microsoft.Win32.Registry.CurrentUser.CreateSubKey(@"Software\Classes\" + Community.LinkScheme);
                k.SetValue("", "URL:rVclient Self-Host community link");
                k.SetValue("URL Protocol", "");
                using var cmd = k.CreateSubKey(@"shell\open\command");
                cmd.SetValue("", $"\"{exe}\" \"%1\"");
            }
            else if (OperatingSystem.IsLinux())
            {
                var apps = Path.Combine(Environment.GetEnvironmentVariable("XDG_DATA_HOME") is { Length: > 0 } x ? x
                    : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "share"), "applications");
                Directory.CreateDirectory(apps);
                File.WriteAllText(Path.Combine(apps, "rvclient-selfhost.desktop"),
                    "[Desktop Entry]\nType=Application\nName=rVclient Self-Host\nExec=\"" + exe + "\" %u\nTerminal=false\nNoDisplay=true\n" +
                    "MimeType=x-scheme-handler/" + Community.LinkScheme + ";\n");
                Process.Start(new ProcessStartInfo("xdg-mime", $"default rvclient-selfhost.desktop x-scheme-handler/{Community.LinkScheme}") { UseShellExecute = false })?.Dispose();
            }
        }
        catch (Exception ex) { Log.Info($"link registration skipped: {ex.Message}"); }
    }
}
