using System.Drawing.Drawing2D;

namespace ChaosGate.Launcher;

public enum GateButtonStyle { Normal, Primary, Caption }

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
                : _hover ? (CloseGlyph ? LauncherTheme.Mix(t.Bad, t.Back, 0.45f) : t.Frame) : BackColor;
        else if (Look == GateButtonStyle.Primary)
            fill = !on ? t.Panel : _down ? LauncherTheme.Mix(t.Accent, t.Panel, 0.75f)
                : _hover ? LauncherTheme.Mix(t.Accent, t.Panel, 0.55f) : LauncherTheme.Mix(t.Accent, t.Panel, 0.32f);
        else
            fill = !on ? t.Panel : _down ? LauncherTheme.Mix(t.Accent, t.Panel, 0.35f) : _hover ? t.Frame : t.Panel;
        using (var b = new SolidBrush(fill))
            g.FillRectangle(b, ClientRectangle);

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

        var border = !on ? t.Border : Look == GateButtonStyle.Primary || _hover || Focused ? t.Accent : t.Border;
        using (var pen = new Pen(border))
            g.DrawRectangle(pen, r);
        if (Look == GateButtonStyle.Primary && on)
            LauncherTheme.Corners(g, new Rectangle(2, 2, Width - 5, Height - 5), t.Accent2, Math.Max(6, Height / 5), 2f);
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
        using (var pen = new Pen(Enabled && (_hover || Focused) ? t.Accent : t.Border))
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

    public StatusRow(string name)
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.ResizeRedraw, true);
        Text = name.ToUpperInvariant();
    }

    public string Value => _value;

    // Tooltip text; the value unless a longer explanation was given.
    public string Detail => _detail ?? _value;

    private string? _detail;

    public void Set(string value, Level level, string? detail = null)
    {
        _detail = detail;
        if (_value == value && _level == level)
            return;
        _value = value;
        _level = level;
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

        var nameX = (int)(lr * 2 + 12);
        TextRenderer.DrawText(g, Text, Fonts.Mono, new Rectangle(nameX, 0, NameWidth, Height), t.Dim,
            TextFormatFlags.VerticalCenter | TextFormatFlags.NoPrefix);
        var valueColor = _level switch { Level.Warn => t.Warn, Level.Bad => t.Bad, Level.Off => t.Dim, _ => t.Fore };
        TextRenderer.DrawText(g, _value, Font, new Rectangle(nameX + NameWidth, 0, Width - nameX - NameWidth, Height), valueColor,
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
        set { _selected = value; Invalidate(); }
    }

    public GateTab(string text)
    {
        SetStyle(ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.UserPaint | ControlStyles.Selectable, true);
        Text = text.ToUpperInvariant();
        Cursor = Cursors.Hand;
        TabStop = true;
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
        var color = _selected ? t.Fore : _hover || Focused ? t.Accent2 : t.Dim;
        LauncherTheme.TextSpaced(g, Text, Fonts.Tab, color, 0, 2, 3f);
        if (_selected)
        {
            using var bar = new SolidBrush(t.Accent);
            g.FillRectangle(bar, 0, Height - 3, Width, 3);
        }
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
        var size = LauncherTheme.MeasureSpaced(g, Text, Fonts.Mono, 2f);
        LauncherTheme.TextSpaced(g, Text, Fonts.Mono, t.Accent, 0, (Height - size.Height) / 2f, 2f);
        using var pen = new Pen(Color.FromArgb(90, t.Border));
        g.DrawLine(pen, size.Width + 10, Height / 2, Width, Height / 2);
    }
}
