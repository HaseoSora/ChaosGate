using System.Numerics;

namespace ChaosGate;

// The gate emblem; same geometry as the launcher's GateEmblem and tools/make_icon.py.
internal static class Brand
{
    public static void Emblem(Vector2 c, float s, double time, Theme t)
    {
        var outer = (float)(time * 42.0 % 360.0);
        var inner = (float)(-time * 67.2 % 360.0);
        var glow = 0.5f + 0.5f * MathF.Sin((float)(time * 1.5));
        Disc(c, s * 0.45f, t.Bg);
        Ring(c, s * 0.45f, MathF.Max(1f, s * 0.012f), 0f, 360f, t.Border);
        for (var k = 0; k < 3; k++)
        {
            Ring(c, s * 0.385f, s * 0.026f, -80f + outer + k * 120f, 100f, t.Accent);
            Ring(c, s * 0.305f, s * 0.044f, -77f + inner + k * 120f, 94f, t.Accent2);
            Blade(c, -90f + k * 120f, s * 0.155f, s * 0.395f, s * 0.042f, t.Accent);
        }
        Draw.Hexagon(c, s * 0.11f, t.Accent2);
        Draw.Hexagon(c, s * 0.064f, t.Bg);
        Draw.Hexagon(c, s * 0.032f, Theme.WithAlpha(t.Accent, 0.6f + 0.4f * glow));
    }

    private static void Disc(Vector2 c, float r, Vector4 color)
    {
        const int n = 40;
        Span<Vector2> p = stackalloc Vector2[n];
        for (var i = 0; i < n; i++)
            p[i] = c + Polar(r, i * 360f / n);
        Draw.Polygon(p, color);
    }

    private static void Ring(Vector2 c, float radius, float width, float startDeg, float sweepDeg, Vector4 color)
    {
        var full = sweepDeg >= 360f;
        var n = Math.Max(4, (int)(sweepDeg / 6f));
        Span<Vector2> p = stackalloc Vector2[n + 1];
        var count = full ? n : n + 1;
        for (var i = 0; i < count; i++)
            p[i] = c + Polar(radius, startDeg + sweepDeg * i / n);
        Draw.Polyline(p[..count], color, width, full);
    }

    private static void Blade(Vector2 c, float angleDeg, float rTip, float rBase, float halfWidth, Vector4 color)
    {
        var u = Polar(1f, angleDeg);
        var n = new Vector2(-u.Y, u.X);
        var mid = (rTip + rBase) / 2;
        var tip = c + u * rTip;
        var b = c + u * rBase;
        Span<Vector2> p = stackalloc Vector2[] { tip, c + u * mid + n * halfWidth, b, c + u * mid - n * halfWidth };
        Draw.Polygon(p, color);
    }

    private static Vector2 Polar(float r, float deg)
    {
        var a = deg * MathF.PI / 180f;
        return new Vector2(MathF.Cos(a), MathF.Sin(a)) * r;
    }
}
