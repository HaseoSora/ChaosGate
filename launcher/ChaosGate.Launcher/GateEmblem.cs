using System.Drawing.Drawing2D;

namespace ChaosGate.Launcher;

public enum GateMode { Idle, Busy, Running, Offline }

// Same geometry as tools/make_icon.py.
public sealed class GateEmblem : Control
{
    private readonly System.Windows.Forms.Timer _timer = new() { Interval = 33 };
    private float _outer, _inner, _phase;
    private GateMode _mode = GateMode.Idle;

    public GateMode Mode
    {
        get => _mode;
        set { _mode = value; Invalidate(); }
    }

    public GateEmblem()
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
        _timer.Tick += (_, _) => Step();
    }

    public bool Animate
    {
        get => _timer.Enabled;
        set => _timer.Enabled = value;
    }

    private void Step()
    {
        var speed = _mode switch { GateMode.Busy => 4.5f, GateMode.Running => 1.4f, GateMode.Offline => 0f, _ => 0.6f };
        _outer = (_outer + speed) % 360f;
        _inner = (_inner - speed * 1.6f) % 360f;
        _phase = (_phase + (_mode == GateMode.Busy ? 0.16f : 0.05f)) % (MathF.PI * 2);
        Invalidate();
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing)
            _timer.Dispose();
        base.Dispose(disposing);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics;
        using (var back = new SolidBrush(BackColor))
            g.FillRectangle(back, ClientRectangle);
        var side = Math.Min(Width, Height) - 2;
        var glow = _mode == GateMode.Offline ? 0f : 0.5f + 0.5f * MathF.Sin(_phase);
        Draw(g, new RectangleF((Width - side) / 2f, (Height - side) / 2f, side, side), _outer, _inner, glow, _mode != GateMode.Offline, halo: true);
    }

    public static void Draw(Graphics g, RectangleF r, float outerRot, float innerRot, float glow, bool lit, bool halo)
    {
        var t = LauncherTheme.Current;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.PixelOffsetMode = PixelOffsetMode.HighQuality;
        var s = r.Width;
        var c = new PointF(r.X + s / 2, r.Y + s / 2);
        var amber = lit ? t.Accent : t.Dim;
        var cream = lit ? t.Accent2 : LauncherTheme.Mix(t.Dim, t.Back, 0.7f);

        if (halo && lit)
        {
            using var path = new GraphicsPath();
            path.AddEllipse(c.X - s * 0.5f, c.Y - s * 0.5f, s, s);
            using var brush = new PathGradientBrush(path)
            {
                CenterColor = Color.FromArgb((int)(28 + 36 * glow), t.Accent),
                SurroundColors = new[] { Color.FromArgb(0, t.Accent) },
            };
            g.FillEllipse(brush, c.X - s * 0.5f, c.Y - s * 0.5f, s, s);
        }

        using (var disc = new SolidBrush(t.Back))
            g.FillEllipse(disc, c.X - s * 0.45f, c.Y - s * 0.45f, s * 0.9f, s * 0.9f);
        using (var edge = new Pen(t.Border, Math.Max(1f, s * 0.012f)))
            g.DrawEllipse(edge, c.X - s * 0.45f, c.Y - s * 0.45f, s * 0.9f, s * 0.9f);

        Arcs(g, c, s * 0.385f, s * 0.026f, amber, -80 + outerRot, 100, 3);
        Arcs(g, c, s * 0.305f, s * 0.044f, cream, -77 + innerRot, 94, 3);

        for (var k = 0; k < 3; k++)
            Blade(g, c, -90 + k * 120, s * 0.155f, s * 0.395f, s * 0.042f, amber);

        LauncherTheme.Hexagon(g, c, s * 0.11f, cream);
        LauncherTheme.Hexagon(g, c, s * 0.064f, t.Back);
        var core = lit ? Color.FromArgb((int)(150 + 105 * glow), t.Accent) : t.Dim;
        LauncherTheme.Hexagon(g, c, s * 0.032f, core);
    }

    private static void Arcs(Graphics g, PointF c, float radius, float width, Color color, float start, float sweep, int count)
    {
        using var pen = new Pen(color, width) { StartCap = LineCap.Flat, EndCap = LineCap.Flat };
        for (var k = 0; k < count; k++)
            g.DrawArc(pen, c.X - radius, c.Y - radius, radius * 2, radius * 2, start + k * 360f / count, sweep);
    }

    private static void Blade(Graphics g, PointF c, float angle, float rTip, float rBase, float halfWidth, Color color)
    {
        var a = angle * MathF.PI / 180f;
        var ux = MathF.Cos(a);
        var uy = MathF.Sin(a);
        var mid = (rTip + rBase) / 2;
        using var brush = new SolidBrush(color);
        g.FillPolygon(brush, new[]
        {
            new PointF(c.X + ux * rTip, c.Y + uy * rTip),
            new PointF(c.X + ux * mid - uy * halfWidth, c.Y + uy * mid + ux * halfWidth),
            new PointF(c.X + ux * rBase, c.Y + uy * rBase),
            new PointF(c.X + ux * mid + uy * halfWidth, c.Y + uy * mid - ux * halfWidth),
        });
    }
}
