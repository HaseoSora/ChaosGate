using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using System.Text;

namespace ChaosGate;

/// <summary>How a <see cref="TextureKey"/> recognises the game's texture.</summary>
public enum TextureMatch
{
    /// <summary>FNV-1a 64 of the pixel bytes as the game uploads them.</summary>
    Exact = 0,
    /// <summary>FNV-1a 64 of the transparency mask (one byte per texel, 1 when alpha is not 0).
    /// Survives colour and palette differences, not a flip or a different layout.</summary>
    AlphaMask = 1,
}

/// <summary>State of the overlay's upload hooks. Unavailable: the DX12 hooks could not be installed, or texture swap
/// turned off after a fault; it can become Unavailable during a session and then stays so until the game closes.</summary>
public enum TextureSwapState { Unavailable = -1, Off = 0, LogOnly = 1, On = 2, OnWithLog = 3 }

/// <summary>What the game shows for a swap now (API level 11). Scale: 0 hidden, 1 at the texture's size, k through a
/// k-times image. NoHd: a later start would not show it in HD either. OtherShown: another swap wins the texture.</summary>
public readonly record struct TextureSwapStatus(bool Loaded, int Scale, bool Pending, bool NoHd = false, bool OtherShown = false);

/// <summary>Identifies one game texture by size and content hash, as the overlay log prints them
/// ("texswap: upload 256x256 fmt=37 exact=... mask=..."). Format 0 accepts any 8-bit RGBA or BGRA format.</summary>
public readonly record struct TextureKey(int Width, int Height, ulong Hash, TextureMatch Match = TextureMatch.Exact, int Format = 0)
{
    /// <summary>Parses "256x256 exact 31436ad0f1f1e4e3" or "256x256 mask faa238f41fb9769a".</summary>
    public static TextureKey Parse(string text)
    {
        var p = text.Split(' ', StringSplitOptions.RemoveEmptyEntries);
        if (p.Length != 3)
            throw new FormatException("expected \"WxH exact|mask hash\"");
        var wh = p[0].Split('x');
        if (wh.Length != 2 || !int.TryParse(wh[0], out var w) || !int.TryParse(wh[1], out var h))
            throw new FormatException("bad size " + p[0]);
        var match = p[1].ToLowerInvariant() switch
        {
            "exact" => TextureMatch.Exact,
            "mask" => TextureMatch.AlphaMask,
            _ => throw new FormatException("bad match kind " + p[1]),
        };
        if (!ulong.TryParse(p[2], NumberStyles.HexNumber, CultureInfo.InvariantCulture, out var hash))
            throw new FormatException("bad hash " + p[2]);
        return new TextureKey(w, h, hash, match);
    }

    public override string ToString() => $"{Width}x{Height} {(Match == TextureMatch.AlphaMask ? "mask" : "exact")} {Hash:x16}";
}

/// <summary>Replaces one game texture with plugin art at its size or 2 to 8 times it (API level 10; live from 11).
/// Changes show at the next frame for a texture held since game start, otherwise at its next upload. Removed on unload.</summary>
public sealed unsafe partial class TextureSwap : IDisposable
{
    private uint _id;
    private PluginLoadContext? _owner;

    // Swaps registered outside a plugin stay alive until disposed.
    private static readonly HashSet<TextureSwap> Unowned = new();

    public TextureKey Key { get; }
    public string Name { get; }
    public bool IsDisposed => _id == 0;

    private TextureSwap(uint id, TextureKey key, string name, PluginLoadContext? owner)
    {
        _id = id;
        Key = key;
        Name = name;
        _owner = owner;
    }

    public static TextureSwapState State =>
        Native.Api == null ? TextureSwapState.Off : (TextureSwapState)Native.Api->TexSwapState();

    /// <summary>Registers straight-alpha RGBA pixels (alpha 255 = opaque) of the texture's size for the texture the key names.
    /// Returns null when refused: swaps off, size over 2048, or memory limit.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static TextureSwap? Register(TextureKey key, ReadOnlySpan<byte> rgba, int stride = 0, string? name = null)
    {
        var owner = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        return RegisterCore(key, key.Width, key.Height, rgba, stride, name, owner);
    }

    /// <summary>Same as <see cref="Register(TextureKey, ReadOnlySpan{byte}, int, string?)"/> with width x height art:
    /// the texture's size, or k times it on both sides (k = 2..8, at most 2048) for HD art.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static TextureSwap? Register(TextureKey key, int width, int height, ReadOnlySpan<byte> rgba, int stride = 0, string? name = null)
    {
        var owner = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        return RegisterCore(key, width, height, rgba, stride, name, owner);
    }

    /// <summary>The HD factor of width x height art for a key: 1 for the texture's size, 2..8 for HD art, 0 when not allowed.</summary>
    public static int Scale(TextureKey key, int width, int height)
    {
        if (key.Width <= 0 || key.Height <= 0 || width <= 0 || height <= 0)
            return 0;
        if (width == key.Width && height == key.Height)
            return 1;
        if (width % key.Width != 0 || height % key.Height != 0)
            return 0;
        var k = width / key.Width;
        return k >= 2 && k <= 8 && height / key.Height == k && width <= MaxSide && height <= MaxSide ? k : 0;
    }

    private const int MaxSide = 2048;

    /// <summary>As <see cref="Register(TextureKey, ReadOnlySpan{byte}, int, string?)"/> with an 8-bit PNG (RGB, RGBA, grey or indexed) at the
    /// texture's size or 2..8 times it. Throws when the file is missing, not a supported PNG, or of another size.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static TextureSwap? RegisterPng(TextureKey key, string path, string? name = null)
    {
        var owner = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        var (w, h, rgba) = Png.Decode(File.ReadAllBytes(path), Math.Min(MaxSide, Math.Max(key.Width, key.Height) * 8));
        if (Scale(key, w, h) == 0)
            throw new ArgumentException($"{Path.GetFileName(path)} is {w}x{h}; the texture is {key.Width}x{key.Height} (HD art: 2 to 8 times that, at most {MaxSide})", nameof(path));
        return RegisterCore(key, w, h, rgba, 0, name ?? Path.GetFileNameWithoutExtension(path), owner);
    }

    private static TextureSwap? RegisterCore(TextureKey key, int width, int height, ReadOnlySpan<byte> rgba, int stride, string? name, PluginLoadContext? owner)
    {
        if (key.Width <= 0 || key.Height <= 0)
            throw new ArgumentOutOfRangeException(nameof(key), "width and height must be positive");
        if (Scale(key, width, height) == 0)
            throw new ArgumentOutOfRangeException(nameof(width), $"{width}x{height} is neither {key.Width}x{key.Height} nor 2 to 8 times it on both sides (at most {MaxSide})");
        var row = (long)width * 4;
        if (stride != 0 && stride < row)
            throw new ArgumentOutOfRangeException(nameof(stride), "stride is smaller than width * 4");
        if (rgba.Length < (stride == 0 ? row : stride) * (height - 1) + row)
            throw new ArgumentException("rgba is smaller than the image", nameof(rgba));
        if (Native.Api == null)
            return null;
        name ??= "unnamed";
        var k = new TexSwapKey
        {
            Width = (uint)key.Width,
            Height = (uint)key.Height,
            Format = (uint)key.Format,
            Match = (uint)key.Match,
            Hash = key.Hash,
        };
        var label = Encoding.UTF8.GetBytes(name + "\0");
        uint id;
        fixed (byte* p = rgba)
        fixed (byte* n = label)
            id = width == key.Width && height == key.Height
                ? Native.Api->TexSwapAdd(&k, p, (uint)stride, n)
                : Native.Api->TexSwapAddScaled(&k, p, (uint)width, (uint)height, (uint)stride, n);
        if (id == 0)
            return null;
        var s = new TextureSwap(id, key, name, owner);
        if (owner == null)
            lock (Unowned)
                Unowned.Add(s);
        else if (!owner.Track(s))
        {
            s.Dispose();
            return null;
        }
        return s;
    }

    /// <summary>A disabled swap shows the game's own pixels again, at the game's next frame for a texture the overlay holds.</summary>
    public bool Enabled
    {
        get => Info().Enabled != 0;
        set
        {
            var id = _id;
            if (id != 0)
                Native.Api->TexSwapEnable(id, value ? (byte)1 : (byte)0);
        }
    }

    /// <summary>New straight-alpha RGBA pixels for this swap, width x height as it was registered with (the texture's
    /// size or its HD size). Textures showing it change at the game's next frame, without a log line, so it can run
    /// every frame (a video). False when refused: another size, a texture pack row, swap unavailable, or the DX12
    /// renderer (not supported there yet). Plugins that also run on older ChaosGate builds should find this method by
    /// reflection.</summary>
    public bool Update(ReadOnlySpan<byte> rgba, int width, int height, int stride = 0)
    {
        var id = _id;
        if (id == 0 || width <= 0 || height <= 0 || stride < 0 || Native.Api == null || Native.Api->TexSwapUpdate == null)
            return false;
        var row = width * 4;
        var pitch = stride == 0 ? row : stride;
        if (pitch < row || (long)pitch * (height - 1) + row > rgba.Length)
            return false;
        fixed (byte* p = rgba)
            return Native.Api->TexSwapUpdate(id, p, (uint)width, (uint)height, (uint)stride) != 0;
    }

    /// <summary>How many uploads were replaced so far.</summary>
    public long Hits => (long)Info().Hits;

    /// <summary>What the game shows for this swap now (API level 11).</summary>
    public TextureSwapStatus Status
    {
        get
        {
            TexSwapShown s = default;
            var id = _id;
            if (id == 0 || Native.Api == null || Native.Api->TexSwapShown(id, &s) == 0)
                return default;
            return new TextureSwapStatus(s.Loaded != 0, (int)s.Scale, s.Pending != 0, (s.Flags & 1) != 0, (s.Flags & 2) != 0);
        }
    }

    private TexSwapInfo Info()
    {
        TexSwapInfo info = default;
        var id = _id;
        if (id != 0)
            Native.Api->TexSwapInfo(id, &info);
        return info;
    }

    public void Dispose()
    {
        var id = Interlocked.Exchange(ref _id, 0);
        if (id == 0)
            return;
        Native.Api->TexSwapRemove(id);
        if (_owner == null)
            lock (Unowned)
                Unowned.Remove(this);
        _owner?.Forget(this);
        _owner = null;
        GC.SuppressFinalize(this);
    }

    ~TextureSwap()
    {
        var id = Interlocked.Exchange(ref _id, 0);
        if (id != 0 && Native.Api != null)
            Native.Api->TexSwapRemove(id);
    }
}
