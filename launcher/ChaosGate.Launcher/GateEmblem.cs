using System.Drawing.Drawing2D;
using System.Drawing.Imaging;

namespace ChaosGate.Launcher;

public enum GateMode { Idle, Busy, Running, Offline }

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

    private static Bitmap? _full, _small;

    private static Bitmap? Mark(bool small)
    {
        var name = small ? "mark-small.png" : "mark.png";
        ref var slot = ref small ? ref _small : ref _full;
        if (slot == null)
        {
            using var stream = typeof(GateEmblem).Assembly.GetManifestResourceStream(name);
            if (stream != null)
            {
                // GDI+ needs the source stream alive for a Bitmap; copy it so the stream can close.
                using var decoded = new Bitmap(stream);
                slot = new Bitmap(decoded);
            }
        }
        return slot;
    }

    public static void Draw(Graphics g, RectangleF r, float outerRot, float innerRot, float glow, bool lit, bool halo)
    {
        var t = LauncherTheme.Current;
        g.SmoothingMode = SmoothingMode.AntiAlias;
        g.InterpolationMode = InterpolationMode.HighQualityBicubic;
        g.PixelOffsetMode = PixelOffsetMode.HighQuality;
        var s = r.Width;
        var c = new PointF(r.X + s / 2, r.Y + s / 2);
        if (halo && lit)
        {
            using var path = new GraphicsPath();
            path.AddEllipse(c.X - s * 0.5f, c.Y - s * 0.5f, s, s);
            using var brush = new PathGradientBrush(path)
            {
                CenterColor = Color.FromArgb((int)(20 + 30 * glow), t.Accent),
                SurroundColors = new[] { Color.FromArgb(0, t.Accent) },
            };
            g.FillEllipse(brush, c.X - s * 0.5f, c.Y - s * 0.5f, s, s);
        }
        if (Mark(s < 96f) is not { } bmp)
            return;
        var col = lit ? t.Accent : t.Dim;
        // The mask is white; scale RGB to the theme colour and keep its alpha.
        using var attrs = new ImageAttributes();
        attrs.SetColorMatrix(new ColorMatrix(new[]
        {
            new[] { col.R / 255f, 0f, 0f, 0f, 0f },
            new[] { 0f, col.G / 255f, 0f, 0f, 0f },
            new[] { 0f, 0f, col.B / 255f, 0f, 0f },
            new[] { 0f, 0f, 0f, 1f, 0f },
            new[] { 0f, 0f, 0f, 0f, 1f },
        }));
        g.DrawImage(bmp, Rectangle.Round(r), 0, 0, bmp.Width, bmp.Height, GraphicsUnit.Pixel, attrs);
    }
}
