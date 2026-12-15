using System.Numerics;

namespace ChaosGate;

// "Scale with window": resizing the manager zooms everything in it. The window size is the stored state (overlay-imgui.ini).
internal static partial class Installer
{
    private static float _zoom = 1f, _zoomScale, _snapZoom = 1f;
    private static Vector2 _rectPos, _rectSize, _press;
    private static bool _haveRect, _snap, _forced, _wasDown, _zoomOn;
    private static ManagerZoom.Drag? _drag;
    private static int _zoomVars;
    private const int ZoomVars = 10;

    private static float Z => Ui.Zoom;
#if CHAOSGATE_TEST
    private static readonly bool TestSweep = Environment.GetEnvironmentVariable("CHAOSGATE_TEST_ZOOMSWEEP") == "1";
#endif

    // ImGui values the framework leaves at their defaults.
    private const float IndentSpacing = 21f, ScrollbarSize = 14f, GrabMinSize = 12f, SeparatorTextBorder = 3f;
    private static readonly Vector2 CellPadding = new(4, 2), SeparatorTextPadding = new(20, 3);

    // Before Begin: sizes the window for this frame and returns the zoom to lay it out with.
    private static float ZoomBeforeBegin()
    {
        var scale = Style.Scale;
        var on = S.ScaleWindow;
        if (on != _zoomOn)
        {
            _zoomOn = on;
            _drag = null;
        }
        if (!on)
        {
            _zoomScale = scale;
            Ui.SetNextWindowSize(ManagerZoom.BaseSize, Cond.FirstUseEver);
            Ui.SetNextWindowSizeConstraints(new Vector2(640, 380), new Vector2(4000, 4000));
            return 1f;
        }
        var b = ManagerZoom.BaseSize * scale;
        var display = Ui.DisplaySize;
        var (min, max) = ManagerZoom.Range(scale, display);
        Ui.SetNextWindowSize(b, Cond.FirstUseEver);
        _forced = false;
        Vector2 pos = default, size = default;
        if (_drag is { } d && Keys.LeftButtonDown)
        {
            // ImGui reports no mouse position after the cursor leaves the window or the game loses focus.
            var mouse = Ui.MousePos;
            (pos, size) = ValidMouse(mouse) ? ManagerZoom.Follow(d, mouse, b, min, max) : (_rectPos, _rectSize);
            _forced = true;
        }
#if CHAOSGATE_TEST
        else if (_haveRect && TestSweep)
        {
            // Harness: a resize that never stops, min to max and back every 4 s.
            var t = Environment.TickCount64 % 4000 / 2000f;
            size = ManagerZoom.SizeAt(b, min + (max - min) * (t < 1f ? t : 2f - t));
            pos = ManagerZoom.KeepOnScreen(_rectPos, _rectSize, size, display);
            _forced = true;
        }
#endif
        else if (_haveRect && (_snap || _zoomScale != scale))
        {
            // A new UI size keeps the zoom; a snap fits the window as it is.
            var z = ManagerZoom.Clamp(_zoomScale != scale ? _zoom : _snapZoom, min, max, _zoom);
            size = ManagerZoom.SizeAt(b, z);
            pos = ManagerZoom.KeepOnScreen(_rectPos, _rectSize, size, display);
            _forced = true;
        }
        _snap = false;
        _zoomScale = scale;
        if (_forced)
        {
            // Min = max = size: ImGui's own resize of this frame lands on the same rect.
            Ui.SetNextWindowPos(pos, Cond.Always);
            Ui.SetNextWindowSize(size, Cond.Always);
            Ui.SetNextWindowSizeConstraints(size, size);
            return ManagerZoom.Clamp(ManagerZoom.Fit(size, b), min, max);
        }
        Ui.SetNextWindowSizeConstraints(b * min, b * max);
        return _haveRect ? ManagerZoom.Clamp(ManagerZoom.Fit(_rectSize, b), min, max) : 1f;
    }

    // After Begin: starts or ends a drag, asks for a snap when the window lost the aspect, and returns this frame's zoom.
    private static float ZoomAfterBegin(Vector2 pos, Vector2 size)
    {
        var down = Keys.LeftButtonDown;
        var z = 1f;
        if (_zoomOn)
        {
            var scale = Style.Scale;
            var b = ManagerZoom.BaseSize * scale;
            var (min, max) = ManagerZoom.Range(scale, Ui.DisplaySize);
            var mouse = Ui.MousePos;
            if (down && !_wasDown && ValidMouse(mouse))
                _press = mouse;
            if (!down)
                _drag = null;
            else if (_drag == null && !_forced && _haveRect && size != _rectSize)
            {
                var edges = ManagerZoom.Classify(_press, _rectPos, _rectPos + _rectSize, pos, pos + size, ManagerZoom.GripSize(scale));
                if (edges != ManagerZoom.Edge.None)
                    _drag = ManagerZoom.Start(pos, pos + size, edges, mouse);
            }
            z = ManagerZoom.Clamp(ManagerZoom.Fit(size, b), min, max, _zoom);
            // A display too small for the minimum zoom (device reset, mode switch) must not shrink the saved window.
            if (!down && max >= ManagerZoom.MinZoom && !ManagerZoom.Fits(size, b, z))
            {
                _snap = true;
                // Keyboard resizing moves one axis: keep the axis that changed, so growing works too.
                var zx = size.X / b.X;
                var zy = size.Y / b.Y;
                _snapZoom = MathF.Abs(zx - _zoom) >= MathF.Abs(zy - _zoom) ? zx : zy;
            }
            _zoom = z;
        }
        _wasDown = down;
        _rectPos = pos;
        _rectSize = size;
        _haveRect = true;
        return z;
    }

    // An exception inside the window leaves the vars to the host's ImGui recovery; the count starts fresh each push.
    private static void PushZoom(float z)
    {
        Ui.Zoom = z;
        _zoomVars = 0;
        if (z == 1f)
            return;
        Ui.PushStyleVar(StyleVar.WindowPadding, Style.WindowPadding * z);
        Ui.PushStyleVar(StyleVar.FramePadding, Style.FramePadding * z);
        Ui.PushStyleVar(StyleVar.ItemSpacing, Style.ItemSpacing * z);
        Ui.PushStyleVar((StyleVar)15, Style.ItemInnerSpacing * z);
        Ui.PushStyleVar((StyleVar)16, IndentSpacing * z);
        Ui.PushStyleVar((StyleVar)17, CellPadding * z);
        Ui.PushStyleVar((StyleVar)18, ScrollbarSize * z);
        Ui.PushStyleVar((StyleVar)21, GrabMinSize * z);
        Ui.PushStyleVar((StyleVar)41, SeparatorTextBorder * z);
        Ui.PushStyleVar((StyleVar)43, SeparatorTextPadding * z);
        _zoomVars = ZoomVars;
    }

    private static void PopZoom()
    {
        if (_zoomVars > 0)
            Ui.PopStyleVar(_zoomVars);
        _zoomVars = 0;
        Ui.Zoom = 1f;
    }

    private static bool ValidMouse(Vector2 m) => MathF.Abs(m.X) < 1e30f && MathF.Abs(m.Y) < 1e30f;

    private static void ZoomMenuClosed()
    {
        _drag = null;
        _wasDown = false;
    }
}
