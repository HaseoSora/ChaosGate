using System.Numerics;

namespace ChaosGate;

// Zoom of the plugin manager: its window size over the base size at the UI size, with the aspect kept.
internal static class ManagerZoom
{
    public static readonly Vector2 BaseSize = new(880, 580);
    public const float MinZoom = 0.75f, MaxZoom = 2.5f;

    // The overlay's default font (Segoe UI) is loaded at this size.
    public const float DefaultFontSize = 17f;

    // Same floor as the native clamp on FontScaleMain.
    public const float MinEffective = 0.6f;

    [Flags]
    public enum Edge { None = 0, Left = 1, Right = 2, Top = 4, Bottom = 8 }

    // A resize in progress: the window rect when it was recognised, the edges that follow the mouse, and their offset from it.
    public readonly record struct Drag(Vector2 Min, Vector2 Max, Edge Edges, Vector2 Grab);

    // The display cap wins over the minimum.
    public static (float Min, float Max) Range(float uiScale, Vector2 display)
    {
        var b = BaseSize * uiScale;
        var max = MaxZoom;
        if (display.X >= 1f && display.Y >= 1f)
            max = MathF.Min(max, MathF.Min(display.X / b.X, display.Y / b.Y));
        var min = MathF.Max(MinZoom, MinEffective / uiScale);
        return (MathF.Min(min, max), max);
    }

    public static float Fit(Vector2 size, Vector2 b) => MathF.Min(size.X / b.X, size.Y / b.Y);

    public static float Clamp(float z, float min, float max, float fallback = 1f) =>
        float.IsFinite(z) ? Math.Clamp(z, min, max) : Math.Clamp(fallback, min, max);

    public static Vector2 SizeAt(Vector2 b, float z) => new(MathF.Round(b.X * z), MathF.Round(b.Y * z));

    // ImGui truncates window sizes, so a pixel either way still counts as the zoomed size.
    public static bool Fits(Vector2 size, Vector2 b, float z)
    {
        var want = SizeAt(b, z);
        return MathF.Abs(size.X - want.X) <= 1f && MathF.Abs(size.Y - want.Y) <= 1f;
    }

    // ImGui's corner grip hover square, trunc(0.75 * trunc(FontSize * 1.35)), at the default font.
    public static float GripSize(float uiScale) => MathF.Floor(MathF.Floor(MathF.Round(DefaultFontSize * uiScale) * 1.35f) * 0.75f);

    // ImGui's WindowBorderHoverPadding: resize borders reach this far outside the window.
    private const float BorderReach = 4f;

    // A press inside a bottom grip moves that corner (ImGui has no top grips); otherwise the edges that moved. A press away
    // from the window (a game window resize that clamped it) is no drag.
    public static Edge Classify(Vector2 press, Vector2 min0, Vector2 max0, Vector2 min1, Vector2 max1, float grip)
    {
        var reach = new Vector2(BorderReach + 1f);
        if (!(press.X >= min0.X - reach.X && press.Y >= min0.Y - reach.Y && press.X <= max0.X + reach.X && press.Y <= max0.Y + reach.Y))
            return Edge.None;
        if (press.Y >= max0.Y - grip)
        {
            if (press.X >= max0.X - grip)
                return Edge.Right | Edge.Bottom;
            if (press.X <= min0.X + grip)
                return Edge.Left | Edge.Bottom;
        }
        var e = Edge.None;
        if (min1.X != min0.X)
            e |= Edge.Left;
        else if (max1.X != max0.X)
            e |= Edge.Right;
        if (min1.Y != min0.Y)
            e |= Edge.Top;
        else if (max1.Y != max0.Y)
            e |= Edge.Bottom;
        return e;
    }

    public static Drag Start(Vector2 min, Vector2 max, Edge edges, Vector2 mouse)
    {
        var grab = new Vector2(
            (edges & Edge.Left) != 0 ? min.X - mouse.X : (edges & Edge.Right) != 0 ? max.X - mouse.X : 0f,
            (edges & Edge.Top) != 0 ? min.Y - mouse.Y : (edges & Edge.Bottom) != 0 ? max.Y - mouse.Y : 0f);
        return new Drag(min, max, edges, grab);
    }

    // One dragged edge sets the zoom from its axis; a corner projects onto the base diagonal.
    public static float DragZoom(Vector2 want, Vector2 b, Edge edges)
    {
        var h = (edges & (Edge.Left | Edge.Right)) != 0;
        var v = (edges & (Edge.Top | Edge.Bottom)) != 0;
        if (h && v)
            return (want.X * b.X + want.Y * b.Y) / (b.X * b.X + b.Y * b.Y);
        return h ? want.X / b.X : want.Y / b.Y;
    }

    // The moving edges follow the mouse; the opposite edges stay, and an edge drag grows the other axis right or down.
    public static (Vector2 Pos, Vector2 Size) Follow(Drag d, Vector2 mouse, Vector2 b, float min, float max)
    {
        var lo = d.Min;
        var hi = d.Max;
        var at = mouse + d.Grab;
        if ((d.Edges & Edge.Left) != 0)
            lo.X = at.X;
        else if ((d.Edges & Edge.Right) != 0)
            hi.X = at.X;
        if ((d.Edges & Edge.Top) != 0)
            lo.Y = at.Y;
        else if ((d.Edges & Edge.Bottom) != 0)
            hi.Y = at.Y;
        var z = Clamp(DragZoom(hi - lo, b, d.Edges), min, max, Fit(d.Max - d.Min, b));
        var size = SizeAt(b, z);
        var pos = new Vector2((d.Edges & Edge.Left) != 0 ? d.Max.X - size.X : d.Min.X, (d.Edges & Edge.Top) != 0 ? d.Max.Y - size.Y : d.Min.Y);
        return (pos, size);
    }

    // A window that was fully on the display stays on it; one placed elsewhere (another screen) keeps its position.
    public static Vector2 KeepOnScreen(Vector2 pos, Vector2 oldSize, Vector2 size, Vector2 display)
    {
        var inside = pos.X >= -0.5f && pos.Y >= -0.5f && pos.X + oldSize.X <= display.X + 0.5f && pos.Y + oldSize.Y <= display.Y + 0.5f;
        return inside ? Vector2.Clamp(pos, Vector2.Zero, Vector2.Max(Vector2.Zero, display - size)) : pos;
    }
}
