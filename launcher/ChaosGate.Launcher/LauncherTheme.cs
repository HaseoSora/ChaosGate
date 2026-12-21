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
        new("ChaosGate", H(0x0E0B14), H(0x17121F), H(0x221B30), H(0x4E4270), H(0xF2EEF8), H(0x968EAE), H(0x7D69AA), H(0xC8C8CC), H(0x8CD8A8), H(0xF0D070), H(0xE04848)),
        new("Word Gate", H(0x0F1C21), H(0x182C32), H(0x1F3A40), H(0x1F6062), H(0xFEFEFE), H(0x7F9A94), H(0x13B3B1), H(0x01B33E), H(0x4FD08A), H(0xE8C25A), H(0xD0566A)),
        new("ALTIMIT OS", H(0x120A04), H(0x1C1209), H(0x2A1A0C), H(0xCC6733), H(0xF2E6D4), H(0x9A7A58), H(0xFE9900), H(0xCC9866), H(0x9CD8A0), H(0xF6E27A), H(0xE86048)),
        new("Gate Hacking", H(0x00070A), H(0x032024), H(0x032D30), H(0x3CCCCD), H(0xFFFFFF), H(0x6A9AB0), H(0x05F3F8), H(0xDBCA38), H(0x5AE8A0), H(0xF4A305), H(0xFF5A5A)),
        new("R:2 Crimson", H(0x0B090A), H(0x1E0A0A), H(0x2E1012), H(0x6E2228), H(0xF5F5F5), H(0x8E8786), H(0xD8404A), H(0xE8C46A), H(0x7CC8A0), H(0xF0A050), H(0xFF6A9A)),
        new("Slate", H(0x0F0F12), H(0x16161A), H(0x24242B), H(0x3C3C48), H(0xE6E6EA), H(0x8C8C99), H(0x5A8CE6), H(0xE0A050), H(0x78D196), H(0xEBBF63), H(0xEB6E6E)),
    };

    public static LauncherTheme Current { get; } = Load();

    // Built from a background and an accent, as the framework's Presets.Custom.
    private static LauncherTheme Custom(Color bg, Color accent)
    {
        var light = (0.2126f * bg.R + 0.7152f * bg.G + 0.0722f * bg.B) / 255f > 0.5f;
        var ink = light ? H(0x141418) : H(0xF2F2F4);
        var lift = light ? Color.Black : Color.White;
        Color Step(float l, float t) => Mix(accent, Mix(lift, bg, l), t);
        var c = All[5];
        return new("Custom", bg, Step(0.04f, 0.06f), Step(0.08f, 0.10f), Mix(accent, bg, 0.5f), ink, Mix(ink, bg, 0.55f),
            accent, Mix(ink, accent, 0.45f), c.Good, c.Warn, c.Bad);
    }

    private static LauncherTheme Load()
    {
        var theme = All[0];
        try
        {
            var path = Path.Combine(LauncherSettings.HomeDir, "chaosgate.json");
            if (!File.Exists(path))
                return theme;
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            string name = "";
            Color? bg = null, accent = null, legacy = null;
            foreach (var p in doc.RootElement.EnumerateObject())
            {
                if (p.Name.Equals("Theme", StringComparison.OrdinalIgnoreCase) && p.Value.ValueKind == JsonValueKind.String)
                    name = p.Value.GetString() ?? "";
                else if (p.Name.Equals("CustomBg", StringComparison.OrdinalIgnoreCase))
                    bg = ReadColour(p.Value);
                else if (p.Name.Equals("CustomAccent", StringComparison.OrdinalIgnoreCase))
                    accent = ReadColour(p.Value);
                else if (p.Name.Equals("AccentOverride", StringComparison.OrdinalIgnoreCase))
                    legacy = ReadColour(p.Value);
            }
            var preset = Find(name) ?? theme;
            // An accent picked over a preset in older versions reads as a Custom theme, as the framework migrates it.
            if (legacy is { } l && !name.Equals("Custom", StringComparison.OrdinalIgnoreCase))
                return Custom(preset.Back, l);
            if (name.Equals("Custom", StringComparison.OrdinalIgnoreCase))
                return Custom(bg ?? All[0].Back, accent ?? All[0].Accent);
            theme = preset;
        }
        catch (Exception)
        {
        }
        return theme;
    }

    private static Color? ReadColour(JsonElement e)
    {
        if (e.ValueKind != JsonValueKind.Array)
            return null;
        var c = e.EnumerateArray().Where(v => v.ValueKind == JsonValueKind.Number).Select(v => v.GetSingle()).ToArray();
        return c.Length >= 3 ? Color.FromArgb(B(c[0]), B(c[1]), B(c[2])) : null;
    }

    private static LauncherTheme? Find(string name)
    {
        // Old preset names.
        if (name.Equals("The World", StringComparison.OrdinalIgnoreCase))
            name = "Word Gate";
        else if (name.Equals("Data Bug", StringComparison.OrdinalIgnoreCase))
            name = "Gate Hacking";
        else if (name.Equals("Fragment Disc", StringComparison.OrdinalIgnoreCase) || name.Equals("Original", StringComparison.OrdinalIgnoreCase))
            name = "ChaosGate";
        else if (name.Equals("ALTIMIT", StringComparison.OrdinalIgnoreCase))
            name = "ALTIMIT OS";
        else if (name.Equals("Classic", StringComparison.OrdinalIgnoreCase))
            name = "Slate";
        return All.FirstOrDefault(t => t.Name.Equals(name, StringComparison.OrdinalIgnoreCase));
    }

    private static int B(float v) => (int)Math.Clamp(MathF.Round(v * 255f), 0, 255);

    public static Color Mix(Color a, Color b, float t) => Color.FromArgb(
        (int)(a.R * t + b.R * (1 - t)), (int)(a.G * t + b.G * (1 - t)), (int)(a.B * t + b.B * (1 - t)));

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
    public static readonly Font Notes = new("Consolas", 9.5f);

    private static Font Make(string family, float size, FontStyle style)
    {
        var f = new Font(family, size, style);
        if (f.Name.Equals(family, StringComparison.OrdinalIgnoreCase))
            return f;
        f.Dispose();
        return new Font("Segoe UI", size * 0.9f, style);
    }

    public static void Smooth(Graphics g)
    {
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.TextRenderingHint = System.Drawing.Text.TextRenderingHint.ClearTypeGridFit;
    }
}
