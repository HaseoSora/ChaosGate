using System.Numerics;

namespace ChaosGate;

// The mark is a white alpha mask tinted with the theme accent; below 96 px the small cut drops the pixel squares and thin arcs.
internal static class Brand
{
    private static GameTexture? _full, _small;
    private static long _retryAt;

    public static void Emblem(Vector2 c, float s, double time, Theme t)
    {
        // Retried every 10 s while texture creation fails (plugins can use up the texture budget).
        if ((_full == null || _small == null) && Environment.TickCount64 >= _retryAt)
        {
            _retryAt = Environment.TickCount64 + 10_000;
            _full ??= Load("mark.png");
            _small ??= Load("mark-small.png");
        }
        var tex = s < 96f ? _small ?? _full : _full ?? _small;
        if (tex == null)
            return;
        var h = new Vector2(s / 2f, s / 2f);
        Draw.Image(tex, c - h, c + h, Vector2.Zero, Vector2.One, t.Accent);
    }

    private static GameTexture? Load(string name)
    {
        try
        {
            using var stream = typeof(Brand).Assembly.GetManifestResourceStream(name);
            if (stream == null)
                return null;
            using var ms = new MemoryStream();
            stream.CopyTo(ms);
            var (w, hgt, rgba) = Png.Decode(ms.ToArray(), 256);
            return GameTexture.Create(w, hgt, rgba);
        }
        catch (Exception ex)
        {
            Host.Log($"{name}: mark not loaded: {ex.Message}");
            return null;
        }
    }
}
