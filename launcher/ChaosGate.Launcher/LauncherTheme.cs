using System.Drawing.Drawing2D;
using System.Text.Json;

namespace ChaosGate.Launcher;

// Same presets as the framework; the theme picked in game is read from data/chaosgate.json.
public sealed record LauncherTheme(string Name, Color Back, Color Panel, Color Frame, Color Border, Color Fore, Color Dim,
    Color Accent, Color Accent2, Color Good, Color Warn, Color Bad)
{
    private static Color H(int rgb) => Color.FromArgb((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);

    public static readonly LauncherTheme[] All =
    {
        new("ALTIMIT", H(0x101010), H(0x181818), H(0x2A2A2A), H(0x8A5418), H(0xF2F0EA), H(0x8C847A), H(0xE8A040), H(0xF8E8A8), H(0x9CD8A0), H(0xF0C848), H(0xE86048)),
        new("The World", H(0x04121C), H(0x082840), H(0x0B3550), H(0x007098), H(0xF8F8F8), H(0x7FA8B8), H(0x00C8E0), H(0xE07030), H(0x60E0A0), H(0xF0C848), H(0xF06050)),
        new("Fragment", H(0x141408), H(0x24240F), H(0x3A3A1C), H(0x886030), H(0xF8F0D8), H(0xA8A078), H(0xE8C040), H(0xB08048), H(0xA8D890), H(0xF0B848), H(0xE86A50)),
        new("Data Bug", H(0x0B0709), H(0x140B0F), H(0x22111A), H(0x6E2233), H(0xF5E6EA), H(0xA08890), H(0xE8334F), H(0x35E0F0), H(0x70E0A0), H(0xF0B860), H(0xFF5060)),
        new("Classic", H(0x0F0F12), H(0x16161A), H(0x24242B), H(0x3C3C48), H(0xE6E6EA), H(0x8C8C99), H(0x5A8CE6), H(0xE0A050), H(0x78D196), H(0xEBBF63), H(0xEB6E6E)),
    };

    public static LauncherTheme Current { get; } = Load();

    private static LauncherTheme Load()
    {
        var theme = All[0];
        try
        {
            var path = Path.Combine(LauncherSettings.HomeDir, "chaosgate.json");
            if (!File.Exists(path))
                return theme;
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            foreach (var p in doc.RootElement.EnumerateObject())
            {
                if (p.Name.Equals("Theme", StringComparison.OrdinalIgnoreCase) && p.Value.ValueKind == JsonValueKind.String)
                    theme = All.FirstOrDefault(t => t.Name.Equals(p.Value.GetString(), StringComparison.OrdinalIgnoreCase)) ?? theme;
            }
            foreach (var p in doc.RootElement.EnumerateObject())
            {
                if (!p.Name.Equals("AccentOverride", StringComparison.OrdinalIgnoreCase) || p.Value.ValueKind != JsonValueKind.Array)
                    continue;
                var c = p.Value.EnumerateArray().Where(v => v.ValueKind == JsonValueKind.Number).Select(v => v.GetSingle()).ToArray();
                if (c.Length >= 3)
                    theme = theme with { Accent = Color.FromArgb(B(c[0]), B(c[1]), B(c[2])) };
            }
        }
        catch (Exception)
        {
        }
        return theme;
    }

    private static int B(float v) => (int)Math.Clamp(MathF.Round(v * 255f), 0, 255);

    public static Color Mix(Color a, Color b, float t) => Color.FromArgb(
        (int)(a.R * t + b.R * (1 - t)), (int)(a.G * t + b.G * (1 - t)), (int)(a.B * t + b.B * (1 - t)));

    public static void Diamond(Graphics g, PointF c, float r, Color color)
    {
        using var brush = new SolidBrush(color);
        g.FillPolygon(brush, new[] { new PointF(c.X, c.Y - r), new PointF(c.X + r, c.Y), new PointF(c.X, c.Y + r), new PointF(c.X - r, c.Y) });
    }

    public static void Hexagon(Graphics g, PointF c, float r, Color color)
    {
        var h = r * 0.866f;
        using var brush = new SolidBrush(color);
        g.FillPolygon(brush, new[]
        {
            new PointF(c.X - r, c.Y), new PointF(c.X - r / 2, c.Y - h), new PointF(c.X + r / 2, c.Y - h),
            new PointF(c.X + r, c.Y), new PointF(c.X + r / 2, c.Y + h), new PointF(c.X - r / 2, c.Y + h),
        });
    }

    public static void TextSpaced(Graphics g, string text, Font font, Color color, float x, float y, float spacing)
    {
        using var brush = new SolidBrush(color);
        var fmt = StringFormat.GenericTypographic;
        foreach (var ch in text)
        {
            var s = ch.ToString();
            if (ch != ' ')
                g.DrawString(s, font, brush, x, y, fmt);
            x += (ch == ' ' ? g.MeasureString("n", font, 100, fmt).Width : g.MeasureString(s, font, 100, fmt).Width) + spacing;
        }
    }

    public static SizeF MeasureSpaced(Graphics g, string text, Font font, float spacing)
    {
        var fmt = StringFormat.GenericTypographic;
        float w = 0, h = 0;
        foreach (var ch in text)
        {
            var m = g.MeasureString(ch == ' ' ? "n" : ch.ToString(), font, 100, fmt);
            w += m.Width + spacing;
            h = Math.Max(h, m.Height);
        }
        return new SizeF(Math.Max(0, w - spacing), h);
    }

    public static void Corners(Graphics g, Rectangle r, Color color, int len = 16, float width = 2f)
    {
        using var pen = new Pen(color, width);
        g.DrawLine(pen, r.Left, r.Top, r.Left + len, r.Top);
        g.DrawLine(pen, r.Left, r.Top, r.Left, r.Top + len);
        g.DrawLine(pen, r.Right, r.Top, r.Right - len, r.Top);
        g.DrawLine(pen, r.Right, r.Top, r.Right, r.Top + len);
        g.DrawLine(pen, r.Left, r.Bottom, r.Left + len, r.Bottom);
        g.DrawLine(pen, r.Left, r.Bottom, r.Left, r.Bottom - len);
        g.DrawLine(pen, r.Right, r.Bottom, r.Right - len, r.Bottom);
        g.DrawLine(pen, r.Right, r.Bottom, r.Right, r.Bottom - len);
    }
}

internal static class Chrome
{
    [System.Runtime.InteropServices.DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(nint hwnd, int attribute, ref int value, int size);

    public static void DarkCaption(Form form)
    {
        var dark = 1;
        DwmSetWindowAttribute(form.Handle, 20, ref dark, sizeof(int));
    }

    // ALTIMIT windows have square corners; Windows 11 rounds borderless windows otherwise.
    public static void SquareCorners(Form form)
    {
        var square = 1;
        DwmSetWindowAttribute(form.Handle, 33, ref square, sizeof(int));
    }

    public static Icon? AppIcon { get; } = LoadIcon();

    private static Icon? LoadIcon()
    {
        try { return Icon.ExtractAssociatedIcon(Environment.ProcessPath ?? Application.ExecutablePath); }
        catch (Exception) { return null; }
    }
}

public sealed class ThemedPanel : Panel
{
    public ThemedPanel()
    {
        DoubleBuffered = true;
        BackColor = LauncherTheme.Current.Panel;
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        var t = LauncherTheme.Current;
        using var border = new Pen(t.Border);
        e.Graphics.DrawRectangle(border, 0, 0, Width - 1, Height - 1);
        using var bar = new SolidBrush(t.Accent);
        e.Graphics.FillRectangle(bar, 0, 0, 3, Height);
    }
}

internal static class Fonts
{
    public static readonly Font Display = Make("Bahnschrift", 22f, FontStyle.Regular);
    public static readonly Font Strip = Make("Consolas", 7.5f, FontStyle.Regular);
    public static readonly Font DisplaySmall = Make("Bahnschrift", 13f, FontStyle.Regular);
    public static readonly Font Mono = Make("Consolas", 8.5f, FontStyle.Regular);
    public static readonly Font Tab = Make("Bahnschrift", 10f, FontStyle.Regular);
    public static readonly Font Play = Make("Bahnschrift", 15f, FontStyle.Regular);
    public static readonly Font Body = new("Segoe UI", 9.5f);

    private static Font Make(string family, float size, FontStyle style)
    {
        var f = new Font(family, size, style);
        return f.Name.Equals(family, StringComparison.OrdinalIgnoreCase) ? f : new Font("Segoe UI", size * 0.9f, style);
    }

    public static void Smooth(Graphics g)
    {
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.TextRenderingHint = System.Drawing.Text.TextRenderingHint.ClearTypeGridFit;
    }
}
