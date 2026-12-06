using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Input;
using Avalonia.Layout;
using Avalonia.Media;

namespace RVSelfHost;

/// <summary>The launcher's look in one place: colours, type sizes and the few building blocks every page uses.</summary>
public static class Ui
{
    // 12-06 redesign (same look as the backend's admin page): deep purple, glass cards, a violet gradient accent.
    public static readonly IBrush Bg = Grad("#160f33", "#0c0919", vertical: true), Nav = Grad("#1c1340", "#0e0a22", vertical: true),
        Surface = B("#B3201740"), Surface2 = B("#992c2056"), Surface3 = B("#993e2d76"),
        Line = B("#40a084ff"), Text = B("#f1edff"), Text2 = B("#b8addf"), Text3 = B("#8a7fb5"),
        Accent = B("#9b6bff"), AccentInk = B("#ffffff"), AccentSoft = B("#339b6bff"), AccentText = B("#c9b3ff"),
        Good = B("#3fd25a"), GoodSoft = B("#2228c878"), Warn = B("#fbb315"), WarnSoft = B("#33fbb315"), Crit = B("#ff6b8b"), CritSoft = B("#33ff4d6d");
    /// <summary>The violet gradient of primary buttons, the selected page and the Play button.</summary>
    public static readonly IBrush Accent2 = Grad3("#8b5cf6", "#b05cf6", "#d26bff");

    public static IBrush Grad(string a, string b, bool vertical = false) => new LinearGradientBrush
    {
        StartPoint = new RelativePoint(0, 0, RelativeUnit.Relative), EndPoint = new RelativePoint(vertical ? 0 : 1, 1, RelativeUnit.Relative),
        GradientStops = { new GradientStop(Color.Parse(a), 0), new GradientStop(Color.Parse(b), 1) },
    };
    public static IBrush Grad3(string a, string b, string c) => new LinearGradientBrush
    {
        StartPoint = new RelativePoint(0, 0, RelativeUnit.Relative), EndPoint = new RelativePoint(1, 1, RelativeUnit.Relative),
        GradientStops = { new GradientStop(Color.Parse(a), 0), new GradientStop(Color.Parse(b), 0.55), new GradientStop(Color.Parse(c), 1) },
    };

    public static IBrush B(string hex) => new SolidColorBrush(Color.Parse(hex));

    public static TextBlock T(string text, double size = 14, IBrush? color = null, FontWeight weight = FontWeight.Normal, bool wrap = true) => new()
    {
        Text = text, FontSize = size, Foreground = color ?? Text, FontWeight = weight,
        TextWrapping = wrap ? TextWrapping.Wrap : TextWrapping.NoWrap, TextTrimming = wrap ? TextTrimming.None : TextTrimming.CharacterEllipsis,
    };

    public static Border Card(Control child, double pad = 20) => new()
    {
        Background = Surface, BorderBrush = Line, BorderThickness = new Thickness(1), CornerRadius = new CornerRadius(16),
        Padding = new Thickness(pad), Child = child,
    };

    public static StackPanel V(double spacing, params Control[] children)
    {
        var p = new StackPanel { Spacing = spacing };
        foreach (var c in children) p.Children.Add(c);
        return p;
    }

    public static StackPanel H(double spacing, params Control[] children)
    {
        var p = new StackPanel { Orientation = Orientation.Horizontal, Spacing = spacing };
        foreach (var c in children) p.Children.Add(c);
        return p;
    }

    public static Button Btn(string text, bool primary = false, double height = 38)
    {
        var b = new Button
        {
            Content = new TextBlock { Text = text, FontWeight = FontWeight.SemiBold, FontSize = 14, VerticalAlignment = VerticalAlignment.Center },
            Height = height, Padding = new Thickness(16, 0), CornerRadius = new CornerRadius(11),
            Background = primary ? Accent2 : Surface3, Foreground = primary ? AccentInk : Text,
            BorderThickness = new Thickness(primary ? 0 : 1), BorderBrush = Line,
            VerticalContentAlignment = VerticalAlignment.Center, Cursor = new Cursor(StandardCursorType.Hand),
        };
        return b;
    }

    public static TextBox Input(string watermark, string text = "") => new()
    {
        Watermark = watermark, Text = text, Height = 40, FontSize = 14, Background = Surface2, BorderBrush = Line,
        CornerRadius = new CornerRadius(11), Padding = new Thickness(12, 9), VerticalContentAlignment = VerticalAlignment.Center,
    };

    /// <summary>A status pill: a dot plus a word, never colour alone.</summary>
    public static Border Pill(string text, IBrush fg, IBrush bg) => new()
    {
        Background = bg, CornerRadius = new CornerRadius(999), Padding = new Thickness(9, 3, 11, 3), VerticalAlignment = VerticalAlignment.Center,
        Child = H(6, new Ellipse { Width = 7, Height = 7, Fill = fg, VerticalAlignment = VerticalAlignment.Center },
            new TextBlock { Text = text, Foreground = fg, FontSize = 12, FontWeight = FontWeight.SemiBold }),
    };

    public static Border Avatar(string name, double size = 34)
    {
        var initials = string.Concat((name ?? "?").Split(' ', StringSplitOptions.RemoveEmptyEntries).Select(w => w[0])).ToUpperInvariant();
        if (initials.Length > 2) initials = initials[..2];
        if (initials.Length == 0) initials = "?";
        return new Border
        {
            Width = size, Height = size, CornerRadius = new CornerRadius(size / 3.4), Background = AccentSoft,
            Child = new TextBlock { Text = initials, Foreground = AccentText, FontWeight = FontWeight.Bold, FontSize = size * 0.36,
                HorizontalAlignment = HorizontalAlignment.Center, VerticalAlignment = VerticalAlignment.Center },
        };
    }

    public static Control Gap(double h) => new Border { Height = h };

    public static ToggleSwitch Switch(bool on) => new() { IsChecked = on, OnContent = "", OffContent = "", MinWidth = 0 };

    public static Grid Row(Control left, Control right)
    {
        var g = new Grid { ColumnDefinitions = new ColumnDefinitions("*,Auto") };
        g.Children.Add(left);
        Grid.SetColumn(right, 1);
        right.VerticalAlignment = VerticalAlignment.Center;
        g.Children.Add(right);
        return g;
    }

    public static Border Divider() => new() { Height = 1, Background = Line, Margin = new Thickness(0, 4) };
}

/// <summary>A filled circle (status dots, avatars' online marks).</summary>
public sealed class Ellipse : Border
{
    public IBrush? Fill { get => Background; set => Background = value; }
    public Ellipse() { CornerRadius = new CornerRadius(999); }
}
