using System.Drawing.Drawing2D;

namespace ChaosGate.Launcher;

public enum GateButtonStyle { Normal, Primary, Caption }

// Shapes, ornaments and type roles shared by the launcher's controls and window.
internal static class Gate
{
    // Header bold, sub-header semilight, menu options regular and larger than the 9.5 pt body.
    public static readonly Font Header = Make("Segoe UI", 20f, FontStyle.Bold);
    public static readonly Font SubHeader = Make("Segoe UI Semilight", 10f, FontStyle.Regular);
    public static readonly Font Menu = Make("Segoe UI", 11f, FontStyle.Regular);

    private static Font Make(string family, float size, FontStyle style)
    {
        var f = new Font(family, size, style);
        if (f.Name.Equals(family, StringComparison.OrdinalIgnoreCase))
            return f;
        f.Dispose();
        return new Font("Segoe UI", size, style);
    }

    public static Color PassiveBar(LauncherTheme t) => LauncherTheme.Mix(t.Accent, t.Back, 0.35f);

    // Hover moves toward the text colour, never toward the accent.
    public static Color Hover(LauncherTheme t, Color c, float f) => LauncherTheme.Mix(t.Fore, c, f);

    // Truncated rectangle through pixel centres; cut corners are top-left and/or bottom-right.
    public static Point[] Chamfer(Rectangle r, int c, bool topLeft, bool bottomRight)
    {
        var p = new List<Point>(6);
        if (topLeft) { p.Add(new Point(r.Left, r.Top + c)); p.Add(new Point(r.Left + c, r.Top)); }
        else p.Add(new Point(r.Left, r.Top));
        p.Add(new Point(r.Right, r.Top));
        if (bottomRight) { p.Add(new Point(r.Right, r.Bottom - c)); p.Add(new Point(r.Right - c, r.Bottom)); }
        else p.Add(new Point(r.Right, r.Bottom));
        p.Add(new Point(r.Left, r.Bottom));
        return p.ToArray();
    }

    // Up triangle with a down triangle below it, shifted right by half a base.
    public static void TrianglePair(Graphics g, PointF pos, float side, Color color)
    {
        var h = side * 0.866f;
        using var b = new SolidBrush(color);
        g.FillPolygon(b, new[] { new PointF(pos.X, pos.Y + h), new PointF(pos.X + side / 2, pos.Y), new PointF(pos.X + side, pos.Y + h) });
        var top = pos.Y + h + side * 0.08f;
        var x = pos.X + side * 0.55f;
        g.FillPolygon(b, new[] { new PointF(x, top), new PointF(x + side, top), new PointF(x + side / 2, top + h) });
    }

    // Two slanted bars, "//", inside the box.
    public static void DoubleSlash(Graphics g, RectangleF box, Color color)
    {
        var w = box.Width * 0.22f;
        using var b = new SolidBrush(color);
        for (var i = 0; i < 2; i++)
        {
            var x = box.Left + i * box.Width * 0.42f;
            g.FillPolygon(b, new[]
            {
                new PointF(x, box.Bottom), new PointF(x + w, box.Bottom),
                new PointF(x + box.Width * 0.58f, box.Top), new PointF(x + box.Width * 0.58f - w, box.Top),
            });
        }
    }
}

public sealed class GateButton : Button
{
    private bool _hover, _down;

    public GateButtonStyle Look { get; set; }
    public bool CloseGlyph { get; set; }
    public bool MinimizeGlyph { get; set; }

    public GateButton()
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint, true);
        FlatStyle = FlatStyle.Flat;
        FlatAppearance.BorderSize = 0;
        Cursor = Cursors.Hand;
    }

    protected override void OnMouseEnter(EventArgs e) { _hover = true; Invalidate(); base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { _hover = _down = false; Invalidate(); base.OnMouseLeave(e); }
    protected override void OnMouseDown(MouseEventArgs e) { _down = e.Button == MouseButtons.Left; Invalidate(); base.OnMouseDown(e); }
    protected override void OnMouseUp(MouseEventArgs e) { _down = false; Invalidate(); base.OnMouseUp(e); }
    protected override void OnEnabledChanged(EventArgs e) { Invalidate(); base.OnEnabledChanged(e); }
    protected override void OnGotFocus(EventArgs e) { Invalidate(); base.OnGotFocus(e); }
    protected override void OnLostFocus(EventArgs e) { Invalidate(); base.OnLostFocus(e); }

    protected override void OnPaint(PaintEventArgs e)
    {
        var t = LauncherTheme.Current;
        var g = e.Graphics;
        Fonts.Smooth(g);
        var r = new Rectangle(0, 0, Width - 1, Height - 1);
        var on = Enabled;

        Color fill;
        if (Look == GateButtonStyle.Caption)
            fill = !on ? t.Back : _down ? LauncherTheme.Mix(CloseGlyph ? t.Bad : t.Accent, t.Back, 0.6f)
                : _hover ? (CloseGlyph ? LauncherTheme.Mix(t.Bad, t.Back, 0.45f) : Gate.Hover(t, BackColor, 0.1f)) : BackColor;
        else if (Look == GateButtonStyle.Primary)
            fill = !on ? t.Panel : _down ? LauncherTheme.Mix(t.Accent, t.Panel, 0.75f)
                : _hover ? Gate.Hover(t, LauncherTheme.Mix(t.Accent, t.Panel, 0.32f), 0.14f) : LauncherTheme.Mix(t.Accent, t.Panel, 0.32f);
        else
            fill = !on ? t.Panel : _down ? LauncherTheme.Mix(t.Accent, t.Panel, 0.35f) : _hover ? Gate.Hover(t, t.Panel, 0.1f) : t.Panel;

        // The primary plate is a truncated rectangle; outside it the control shows its BackColor.
        var cut = Math.Max(6, Height / 5);
        var plate = Look == GateButtonStyle.Primary ? Gate.Chamfer(r, cut, false, true) : null;
        if (plate != null)
        {
            using (var back = new SolidBrush(BackColor))
                g.FillRectangle(back, ClientRectangle);
            using var b = new SolidBrush(fill);
            g.FillPolygon(b, plate);
        }
        else
        {
            using var b = new SolidBrush(fill);
            g.FillRectangle(b, ClientRectangle);
        }

        var fore = on ? t.Fore : t.Dim;
        if (Look == GateButtonStyle.Caption)
        {
            var k = Height / 30f;
            using var pen = new Pen(fore, 1.2f * k);
            var c = new PointF(Width / 2f, Height / 2f);
            var s = 5f * k;
            if (CloseGlyph)
            {
                g.DrawLine(pen, c.X - s, c.Y - s, c.X + s, c.Y + s);
                g.DrawLine(pen, c.X - s, c.Y + s, c.X + s, c.Y - s);
            }
            else if (MinimizeGlyph)
                g.DrawLine(pen, c.X - s, c.Y + 1, c.X + s, c.Y + 1);
            return;
        }

        var border = !on ? t.Border
            : Look == GateButtonStyle.Primary ? (_hover ? Gate.Hover(t, t.Accent, 0.35f) : t.Accent)
            : Focused ? t.Accent : _hover ? Gate.Hover(t, t.Border, 0.4f) : t.Border;
        using (var pen = new Pen(border))
        {
            if (plate != null)
            {
                var mode = g.SmoothingMode;
                g.SmoothingMode = SmoothingMode.None;
                g.DrawPolygon(pen, plate);
                g.SmoothingMode = mode;
            }
            else
                g.DrawRectangle(pen, r);
        }
        if (Focused && ShowFocusCues && Look == GateButtonStyle.Primary)
        {
            using var dot = new Pen(LauncherTheme.Mix(t.Fore, t.Accent, 0.5f)) { DashStyle = DashStyle.Dot };
            g.DrawPolygon(dot, Gate.Chamfer(new Rectangle(3, 3, Width - 7, Height - 7), Math.Max(3, cut - 3), false, true));
        }
        if (Focused && ShowFocusCues && Look != GateButtonStyle.Primary)
        {
            using var dot = new Pen(LauncherTheme.Mix(t.Accent, t.Panel, 0.6f)) { DashStyle = DashStyle.Dot };
            g.DrawRectangle(dot, 3, 3, Width - 7, Height - 7);
        }

        if (Look == GateButtonStyle.Primary)
        {
            var size = LauncherTheme.MeasureSpaced(g, Text, Font, 6f);
            LauncherTheme.TextSpaced(g, Text, Font, on ? t.Fore : t.Dim, (Width - size.Width) / 2f, (Height - size.Height) / 2f, 6f);
        }
        else
            TextRenderer.DrawText(g, Text, Font, ClientRectangle, fore,
                TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }
}

public sealed class GateCheck : CheckBox
{
    private bool _hover;

    public GateCheck()
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint, true);
        Cursor = Cursors.Hand;
        AutoSize = false;
    }

    protected override void OnMouseEnter(EventArgs e) { _hover = true; Invalidate(); base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { _hover = false; Invalidate(); base.OnMouseLeave(e); }

    protected override void OnPaint(PaintEventArgs e)
    {
        var t = LauncherTheme.Current;
        var g = e.Graphics;
        Fonts.Smooth(g);
        using (var back = new SolidBrush(Parent?.BackColor ?? t.Back))
            g.FillRectangle(back, ClientRectangle);

        var box = (int)(Height * 0.6f);
        var y = (Height - box) / 2;
        var r = new Rectangle(1, y, box, box);
        using (var fill = new SolidBrush(t.Back))
            g.FillRectangle(fill, r);
        using (var pen = new Pen(!Enabled ? t.Border : Focused ? t.Accent : _hover ? Gate.Hover(t, t.Border, 0.4f) : t.Border))
            g.DrawRectangle(pen, r);
        if (Checked)
            LauncherTheme.Hexagon(g, new PointF(r.X + box / 2f + 0.5f, r.Y + box / 2f + 0.5f), box * 0.36f, Enabled ? t.Accent : t.Dim);

        var text = new Rectangle(box + 10, 0, Width - box - 10, Height);
        TextRenderer.DrawText(g, Text, Font, text, Enabled ? t.Fore : t.Dim,
            TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }
}

public enum Level { Off, Good, Warn, Bad, Info }

public sealed class StatusRow : Control
{
    private string _value = "";
    private Level _level = Level.Off;

    public int NameWidth { get; set; } = 96;

    private readonly string _name;

    public StatusRow(string name)
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
        _name = name;
        Text = name.ToUpperInvariant();
        AccessibleRole = AccessibleRole.StaticText;
        AccessibleName = name;
    }

    public string Value => _value;

    // The longer explanation, else the value only when it is cut off.
    public string? Tip => _detail ?? (TextRenderer.MeasureText(_value, Font).Width > ValueBounds.Width ? _value : null);

    private int NameX => (int)(Height * 0.17f * 2 + 12);

    private Rectangle ValueBounds => new(NameX + NameWidth, 0, Width - NameX - NameWidth, Height);

    private string? _detail;

    public void Set(string value, Level level, string? detail = null)
    {
        _detail = detail;
        if (_value == value && _level == level)
            return;
        _value = value;
        _level = level;
        AccessibleName = _name + ": " + value;
        Invalidate();
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var t = LauncherTheme.Current;
        var g = e.Graphics;
        Fonts.Smooth(g);
        using (var back = new SolidBrush(Parent?.BackColor ?? t.Back))
            g.FillRectangle(back, ClientRectangle);

        var lamp = _level switch { Level.Good => t.Good, Level.Warn => t.Warn, Level.Bad => t.Bad, Level.Info => t.Accent, _ => t.Border };
        var cy = Height / 2f;
        var lr = Height * 0.17f;
        if (_level is Level.Good or Level.Warn or Level.Bad)
            LauncherTheme.Hexagon(g, new PointF(lr + 2, cy), lr * 1.9f, Color.FromArgb(50, lamp));
        LauncherTheme.Hexagon(g, new PointF(lr + 2, cy), lr, lamp);

        var nameX = NameX;
        TextRenderer.DrawText(g, Text, Fonts.Mono, new Rectangle(nameX, 0, NameWidth, Height), t.Dim,
            TextFormatFlags.VerticalCenter | TextFormatFlags.NoPrefix);
        var valueColor = _level switch { Level.Warn => t.Warn, Level.Bad => t.Bad, Level.Off => t.Dim, _ => t.Fore };
        TextRenderer.DrawText(g, _value, Font, ValueBounds, valueColor,
            TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);

        using var line = new Pen(Color.FromArgb(60, t.Border));
        g.DrawLine(line, nameX, Height - 1, Width, Height - 1);
    }
}

public sealed class GateTab : Control
{
    private bool _selected, _hover;

    public bool Selected
    {
        get => _selected;
        set
        {
            if (_selected == value)
                return;
            _selected = value;
            Invalidate();
            AccessibilityNotifyClients(AccessibleEvents.StateChange, -1);
        }
    }

    public GateTab(string text)
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.Selectable, true);
        Text = text.ToUpperInvariant();
        Cursor = Cursors.Hand;
        TabStop = true;
        AccessibleRole = AccessibleRole.PageTab;
        AccessibleName = text;
    }

    protected override AccessibleObject CreateAccessibilityInstance() => new TabAccessible(this);

    private sealed class TabAccessible : ControlAccessibleObject
    {
        private readonly GateTab _tab;

        public TabAccessible(GateTab tab) : base(tab) => _tab = tab;

        public override AccessibleStates State =>
            base.State | AccessibleStates.Selectable | (_tab.Selected ? AccessibleStates.Selected : AccessibleStates.None);

        public override string DefaultAction => "Switch";

        public override void DoDefaultAction() => _tab.InvokeOnClick(_tab, EventArgs.Empty);
    }

    protected override void OnMouseEnter(EventArgs e) { _hover = true; Invalidate(); base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { _hover = false; Invalidate(); base.OnMouseLeave(e); }
    protected override void OnGotFocus(EventArgs e) { Invalidate(); base.OnGotFocus(e); }
    protected override void OnLostFocus(EventArgs e) { Invalidate(); base.OnLostFocus(e); }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        if (e.KeyCode is Keys.Enter or Keys.Space)
            OnClick(EventArgs.Empty);
        base.OnKeyDown(e);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var t = LauncherTheme.Current;
        var g = e.Graphics;
        Fonts.Smooth(g);
        using (var back = new SolidBrush(Parent?.BackColor ?? t.Back))
            g.FillRectangle(back, ClientRectangle);
        var color = _selected ? t.Fore : _hover || Focused ? Gate.Hover(t, t.Dim, 0.6f) : t.Dim;
        LauncherTheme.TextSpaced(g, Text, Gate.Menu, color, 0, 1, 2f);
        var thick = Math.Max(3, Height / 9);
        using var bar = new SolidBrush(_selected ? t.Accent : Gate.PassiveBar(t));
        if (_selected)
            g.FillRectangle(bar, 0, Height - thick, Width, thick);
        else
            g.FillRectangle(bar, 0, Height - Math.Max(1, thick / 3), Width, Math.Max(1, thick / 3));
    }
}

public sealed class SectionLabel : Control
{
    public SectionLabel(string text)
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint, true);
        Text = text.ToUpperInvariant();
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var t = LauncherTheme.Current;
        var g = e.Graphics;
        Fonts.Smooth(g);
        using (var back = new SolidBrush(Parent?.BackColor ?? t.Back))
            g.FillRectangle(back, ClientRectangle);
        var size = LauncherTheme.MeasureSpaced(g, Text, Gate.SubHeader, 1.5f);
        LauncherTheme.TextSpaced(g, Text, Gate.SubHeader, LauncherTheme.Mix(t.Fore, t.Dim, 0.75f), 0, (Height - size.Height) / 2f, 1.5f);
        using var pen = new Pen(Color.FromArgb(90, t.Border));
        g.DrawLine(pen, size.Width + 10, Height / 2, Width, Height / 2);
    }
}
