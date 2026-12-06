using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Shapes;
using Avalonia.Media;

namespace RVSelfHost;

/// <summary>The hero banner's artwork, drawn in code (no game art is shipped): a city skyline at sunset with an airship.
/// Fixed seed, so it looks the same every start.</summary>
public static class Art
{
    private static IBrush Lin(params (string c, double at)[] stops)
    {
        var b = new LinearGradientBrush { StartPoint = new RelativePoint(0, 0, RelativeUnit.Relative), EndPoint = new RelativePoint(0, 1, RelativeUnit.Relative) };
        foreach (var (c, at) in stops) b.GradientStops.Add(new GradientStop(Color.Parse(c), at));
        return b;
    }

    public static Control Skyline()
    {
        const double W = 1400, H = 340;
        var c = new Canvas { Width = W, Height = H, ClipToBounds = true };
        c.Children.Add(new Rectangle { Width = W, Height = H, Fill = Lin(("#2a1660", 0), ("#7b2f8f", .45), ("#f0705a", .78), ("#ffb36b", 1)) });
        // the sun, low over the city
        var sun = new Ellipse { Width = 220, Height = 220, Fill = new RadialGradientBrush { GradientStops = { new GradientStop(Color.Parse("#fff1b8"), 0), new GradientStop(Color.Parse("#ffb04d"), .55), new GradientStop(Color.Parse("#00ffb04d"), 1) } } };
        Canvas.SetLeft(sun, 820); Canvas.SetTop(sun, 150); c.Children.Add(sun);
        var rnd = new Random(7);
        // two rows of buildings: far (lighter), near (darker, lit windows)
        foreach (var (shade, minH, maxH, top) in new[] { ("#5a2a78", 90.0, 200.0, 0.0), ("#1d1033", 60.0, 230.0, 1.0) })
        {
            double x = 480;
            while (x < W)
            {
                var w = rnd.Next(36, 92);
                var h = rnd.Next((int)minH, (int)maxH);
                var b = new Rectangle { Width = w, Height = h, Fill = Brush.Parse(shade) };
                Canvas.SetLeft(b, x); Canvas.SetTop(b, H - h); c.Children.Add(b);
                if (top > 0)
                    for (double wy = H - h + 12; wy < H - 10; wy += 16)
                        for (double wx = x + 7; wx < x + w - 8; wx += 12)
                            if (rnd.NextDouble() < .32)
                            {
                                var win = new Rectangle { Width = 5, Height = 7, Fill = Brush.Parse(rnd.NextDouble() < .5 ? "#ffcf7a" : "#c9a6ff"), Opacity = .85 };
                                Canvas.SetLeft(win, wx); Canvas.SetTop(win, wy); c.Children.Add(win);
                            }
                x += w + rnd.Next(2, 12);
            }
        }
        // an airship
        var ship = new Ellipse { Width = 120, Height = 38, Fill = Lin(("#c9b8ff", 0), ("#6f55c8", 1)) };
        Canvas.SetLeft(ship, 1010); Canvas.SetTop(ship, 46); c.Children.Add(ship);
        var gondola = new Rectangle { Width = 30, Height = 9, Fill = Brush.Parse("#3a2a6a"), RadiusX = 3, RadiusY = 3 };
        Canvas.SetLeft(gondola, 1055); Canvas.SetTop(gondola, 82); c.Children.Add(gondola);
        var mark = new TextBlock { Text = "rV", Foreground = Brush.Parse("#2a1660"), FontWeight = FontWeight.Black, FontSize = 16 };
        Canvas.SetLeft(mark, 1058); Canvas.SetTop(mark, 54); c.Children.Add(mark);
        return new Viewbox { Stretch = Stretch.UniformToFill, Child = c, HorizontalAlignment = Avalonia.Layout.HorizontalAlignment.Right };
    }

    /// <summary>A small line chart of recent values (0..max).</summary>
    public static Control Spark(IEnumerable<double> values, IBrush color, double max = 0)
    {
        var v = values.ToList();
        var c = new Canvas { Width = 120, Height = 26 };
        if (v.Count < 2) return c;
        var top = max > 0 ? max : Math.Max(1, v.Max());
        var pts = v.Select((y, i) => new Point(i * 120.0 / (v.Count - 1), 24 - Math.Min(1, y / top) * 22)).ToList();
        c.Children.Add(new Polyline { Points = pts, Stroke = color, StrokeThickness = 2, StrokeJoin = PenLineJoin.Round });
        return c;
    }
}
