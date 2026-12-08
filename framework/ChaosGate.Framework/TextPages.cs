using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;

namespace ChaosGate;

/// <summary>What the overlay does with the game's 128-wide text pages (API level 12).</summary>
public enum TextPageMode
{
    /// <summary>Pages are left as the game draws them. Pages already shown in HD look like the game's again.</summary>
    Off = 0,
    /// <summary>Pages are decoded and counted only (<see cref="TextPageStats"/>); nothing changes on screen.</summary>
    Count = 1,
    /// <summary>Pages are shown through an HD image holding the game's pixels, each one a k x k block: looks like the game.</summary>
    Upscale = 2,
    /// <summary>Glyphs the font knows are drawn from the HD glyph set; other cells as in <see cref="Upscale"/>.</summary>
    Glyphs = 3,
}

/// <summary>Counters of the overlay's text-page layer since the game started (API level 12).</summary>
public readonly record struct TextPageStats(
    TextPageMode Mode, int Scale, int GlyphScale, bool FontLoaded, int Alive, int HdKb,
    long Seen, long Text, long NotText, long Promoted, long Shared, long LeftAsDrawn, long Glyphs, long Unknown,
    long Rewritten, long Freed, long SlowestMicroseconds);

/// <summary>Draws the game's text pages at a higher resolution (API level 12).
/// The game rasterises text into 128-wide 4-bit pages (cells 7x16 and 14x16, rows bottom-up) and uploads them as RGBA through
/// its 16-colour text palette. With a font set, the overlay maps each upload back to palette levels, decodes the cells against
/// the font's glyphs and shows the page through its own k-times image. Mode and glyph changes apply to pages already on screen
/// at the game's next frames; a new scale applies to pages uploaded from then on.
/// Needs texture swaps on at game start: see <see cref="PluginContext.RequestTextureSwap(bool)"/>. One plugin owns the layer at a
/// time; its settings are cleared when it unloads. Calls are thread-safe and may run off the render thread.</summary>
public static unsafe class TextPages
{
    public const int HalfWidth = 7, FullWidth = 14, CellHeight = 16, MinScale = 2, MaxScale = 8;

    private static readonly object Gate = new();
    private static PluginLoadContext? _owner;
    private static int _halfCount, _fullCount;

    /// <summary>True when the overlay accepts text-page settings: texture swaps were on at game start.</summary>
    public static bool Available => Native.Api != null && TextureSwap.State >= TextureSwapState.On;

    /// <summary>Sets the font the pages are decoded with. <paramref name="palette"/>: the 16 RGBA values the game uploads for
    /// levels 0..15 (R in the low byte, alpha as uploaded), all distinct. <paramref name="half"/>: halfCount cells of 7x16
    /// levels, <paramref name="full"/>: fullCount cells of 14x16 levels, row-major, top row first. Clears the glyph set when
    /// its size no longer fits. False when refused (layer unavailable or data out of range).</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool SetFont(ReadOnlySpan<uint> palette, ReadOnlySpan<byte> half, int halfCount, ReadOnlySpan<byte> full, int fullCount)
    {
        if (palette.Length != 16)
            throw new ArgumentException("the palette has 16 entries", nameof(palette));
        if (halfCount <= 0 || fullCount <= 0 || half.Length < (long)halfCount * HalfWidth * CellHeight || full.Length < (long)fullCount * FullWidth * CellHeight)
            throw new ArgumentException("glyph tables smaller than their counts");
        if (!Claim(Assembly.GetCallingAssembly()))
            return false;
        var f = new TexTextFont
        {
            Size = (uint)sizeof(TexTextFont), HalfCount = (uint)halfCount, FullCount = (uint)fullCount,
            HalfLen = (ulong)half.Length, FullLen = (ulong)full.Length,
        };
        for (var i = 0; i < 16; i++)
            f.Palette[i] = palette[i];
        fixed (byte* h = half)
        fixed (byte* u = full)
        {
            f.Half = h;
            f.Full = u;
            if (Native.Api->TexTextFont(&f) == 0)
                return false;
        }
        lock (Gate)
        {
            _halfCount = halfCount;
            _fullCount = fullCount;
        }
        return true;
    }

    /// <summary>Sets the HD glyph set for one scale (2..8). <paramref name="ramp"/>: 256 RGBA values (R in the low byte) the glyph
    /// bytes map to; entry 0 is always the page background. <paramref name="half"/> and <paramref name="full"/>: one byte per HD
    /// pixel, for every glyph of the font, cells of 7k x 16k and 14k x 16k, row-major, top row first. Needs a font.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool SetGlyphs(int scale, ReadOnlySpan<uint> ramp, ReadOnlySpan<byte> half, ReadOnlySpan<byte> full)
    {
        if (scale < MinScale || scale > MaxScale)
            throw new ArgumentOutOfRangeException(nameof(scale), "scale is 2 to 8");
        if (ramp.Length != 256)
            throw new ArgumentException("the ramp has 256 entries", nameof(ramp));
        int hc, fc;
        lock (Gate)
        {
            hc = _halfCount;
            fc = _fullCount;
        }
        long kk = (long)scale * scale;
        if (hc == 0 || half.Length < hc * HalfWidth * CellHeight * kk || full.Length < fc * FullWidth * CellHeight * kk)
            throw new ArgumentException("glyph tables smaller than the font's glyph counts at this scale (or no font set)");
        if (!Claim(Assembly.GetCallingAssembly()))
            return false;
        var g = new TexTextGlyphs { Size = (uint)sizeof(TexTextGlyphs), Scale = (uint)scale, HalfLen = (ulong)half.Length, FullLen = (ulong)full.Length };
        for (var i = 0; i < 256; i++)
            g.Ramp[i] = ramp[i];
        fixed (byte* h = half)
        fixed (byte* u = full)
        {
            g.Half = h;
            g.Full = u;
            return Native.Api->TexTextGlyphs(&g) != 0;
        }
    }

    /// <summary>Removes the glyph set; pages in <see cref="TextPageMode.Glyphs"/> show as in <see cref="TextPageMode.Upscale"/>.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool ClearGlyphs() =>
        Claim(Assembly.GetCallingAssembly()) && Native.Api->TexTextGlyphs(null) != 0;

    /// <summary>Removes the font: no page is inspected any more.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool ClearFont() =>
        Claim(Assembly.GetCallingAssembly()) && Native.Api->TexTextFont(null) != 0;

    /// <summary>Sets the mode, and for <see cref="TextPageMode.Upscale"/> and <see cref="TextPageMode.Glyphs"/> the scale (2..8)
    /// of pages uploaded from now on.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool SetMode(TextPageMode mode, int scale = 0)
    {
        if (mode < TextPageMode.Off || mode > TextPageMode.Glyphs)
            throw new ArgumentOutOfRangeException(nameof(mode));
        if (mode >= TextPageMode.Upscale && (scale < MinScale || scale > MaxScale))
            throw new ArgumentOutOfRangeException(nameof(scale), "scale is 2 to 8");
        if (mode == TextPageMode.Off && Native.Api == null)
            return true;
        return Claim(Assembly.GetCallingAssembly()) && Native.Api->TexTextMode((uint)mode, (uint)scale) != 0;
    }

    public static TextPageStats Stats
    {
        get
        {
            TexTextStats s = default;
            s.Size = (uint)sizeof(TexTextStats);
            if (Native.Api == null || Native.Api->TexTextStats(&s) == 0)
                return default;
            return new TextPageStats((TextPageMode)s.Mode, (int)s.Scale, (int)s.GlyphScale, s.FontLoaded != 0, (int)s.Alive, (int)s.HdKb,
                (long)s.Seen, (long)s.Text, (long)s.NotText, (long)s.Promoted, (long)s.Shared, (long)s.Vanilla, (long)s.Glyphs,
                (long)s.Unknown, (long)s.Rewrites, (long)s.Freed, (long)s.SlowestUs);
        }
    }

    // The first caller owns the layer until it unloads; calls from another plugin are refused meanwhile.
    private static bool Claim(Assembly caller)
    {
        if (Native.Api == null)
            return false;
        var alc = AssemblyLoadContext.GetLoadContext(caller) as PluginLoadContext;
        lock (Gate)
        {
            if (alc == null || _owner == alc)
                return true;
            if (_owner != null || alc.Released)
                return false;
            _owner = alc;
            return true;
        }
    }

    internal static void Release(PluginLoadContext alc)
    {
        lock (Gate)
        {
            if (_owner != alc)
                return;
            _owner = null;
        }
        if (Native.Api == null)
            return;
        Native.Api->TexTextMode(0, 0);
        Native.Api->TexTextFont(null);
    }
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct TexTextFont
{
    public uint Size;
    public fixed uint Palette[16];
    public uint HalfCount, FullCount;
    public byte* Half;
    public byte* Full;
    public ulong HalfLen, FullLen;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct TexTextGlyphs
{
    public uint Size, Scale;
    public fixed uint Ramp[256];
    public byte* Half;
    public byte* Full;
    public ulong HalfLen, FullLen;
}

[StructLayout(LayoutKind.Sequential)]
internal struct TexTextStats
{
    public uint Size, Mode, Scale, GlyphScale, FontLoaded, Alive, HdKb, Reserved;
    public ulong Seen, Text, NotText, Promoted, Shared, Vanilla, Glyphs, Unknown, Rewrites, Freed, SlowestUs;
}
