using System.Drawing.Drawing2D;
using System.Drawing.Imaging;

namespace ChaosGate.Launcher;

public enum GateMode { Idle, Busy, Running, Offline }

public sealed class GateEmblem : Control
{
    private readonly System.Windows.Forms.Timer _timer = new() { Interval = 33 };
    private float _phase;
    private bool _animate;
    private GateMode _mode = GateMode.Idle;

    public GateMode Mode
    {
        get => _mode;
        set
        {
            if (_mode == value)
                return;
            _mode = value;
            SyncTimer();
            Invalidate();
        }
    }

    public GateEmblem()
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
        _timer.Tick += (_, _) => Step();
    }

    public bool Animate
    {
        get => _animate;
        set
        {
            _animate = value;
            SyncTimer();
        }
    }

    // Offline draws a still image.
    private void SyncTimer() => _timer.Enabled = _animate && _mode != GateMode.Offline;

    private void Step()
    {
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
        Draw(g, new RectangleF((Width - side) / 2f, (Height - side) / 2f, side, side), glow, _mode != GateMode.Offline, halo: true);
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

    public static void Draw(Graphics g, RectangleF r, float glow, bool lit, bool halo)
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
        var at = Rectangle.Round(r);
        if (Tinted(at.Size, lit ? t.Accent : t.Dim, s < 96f) is not { } mark)
            return;
        g.InterpolationMode = InterpolationMode.NearestNeighbor;
        g.DrawImage(mark, at, 0, 0, mark.Width, mark.Height, GraphicsUnit.Pixel);
    }

    private static readonly Dictionary<(Size, int), Bitmap> Marks = new();

    // Scaling and tinting the mark costs far more than drawing it, and neither changes between frames.
    private static Bitmap? Tinted(Size size, Color col, bool small)
    {
        if (size.Width <= 0 || size.Height <= 0 || Mark(small) is not { } bmp)
            return null;
        if (Marks.TryGetValue((size, col.ToArgb()), out var ready))
            return ready;
        if (Marks.Count >= 8)
        {
            foreach (var old in Marks.Values)
                old.Dispose();
            Marks.Clear();
        }
        var made = new Bitmap(size.Width, size.Height, PixelFormat.Format32bppPArgb);
        using var g = Graphics.FromImage(made);
        g.InterpolationMode = InterpolationMode.HighQualityBicubic;
        g.PixelOffsetMode = PixelOffsetMode.HighQuality;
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
        g.DrawImage(bmp, new Rectangle(Point.Empty, size), 0, 0, bmp.Width, bmp.Height, GraphicsUnit.Pixel, attrs);
        return Marks[(size, col.ToArgb())] = made;
    }
}
