using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;

namespace ChaosGate;

/// <summary>How the art of a <see cref="StreamedTexture"/> is stored in the pack file (plugin API level 20).</summary>
public enum StreamedArtFormat : uint
{
    /// <summary>Tightly packed straight-alpha RGBA8.</summary>
    Rgba8 = 0,
    /// <summary>BC1 blocks, 8 bytes per 4x4 texels; 3-colour blocks give transparent black.</summary>
    Bc1 = 1,
    /// <summary>BC3 blocks, 16 bytes per 4x4 texels.</summary>
    Bc3 = 2,
}

/// <summary>One texture of a <see cref="StreamedTexturePack"/>: an exact RGBA8 UNORM key (format 37) and its art of
/// ArtWidth x ArtHeight at ByteOffset in the pack file, in the texture's aspect ratio. BC art has sides that are
/// multiples of 4 and an offset that is a multiple of its block size; it is decoded to RGBA8 before the upload.</summary>
[StructLayout(LayoutKind.Sequential)]
public readonly struct StreamedTexture
{
    public readonly ulong Hash, ByteOffset;
    public readonly uint Width, Height, ArtWidth, ArtHeight;
    public readonly StreamedArtFormat ArtFormat;
    private readonly uint _reserved;

    public StreamedTexture(TextureKey key, ulong byteOffset, uint artWidth, uint artHeight)
        : this(key, byteOffset, artWidth, artHeight, StreamedArtFormat.Rgba8)
    {
    }

    public StreamedTexture(TextureKey key, ulong byteOffset, uint artWidth, uint artHeight, StreamedArtFormat artFormat)
    {
        if (key.Width <= 0 || key.Height <= 0 || key.Match != TextureMatch.Exact || key.Format != 37)
            throw new ArgumentException("An exact key with format 37 (RGBA8 UNORM) is required.", nameof(key));
        if (artWidth == 0 || artHeight == 0)
            throw new ArgumentOutOfRangeException(nameof(artWidth), "The art size must be positive.");
        if (artFormat is not (StreamedArtFormat.Rgba8 or StreamedArtFormat.Bc1 or StreamedArtFormat.Bc3))
            throw new ArgumentOutOfRangeException(nameof(artFormat));
        if (artFormat != StreamedArtFormat.Rgba8)
        {
            if (artWidth % 4 != 0 || artHeight % 4 != 0)
                throw new ArgumentException("BC art must have sides that are multiples of 4.", nameof(artWidth));
            if (byteOffset % (artFormat == StreamedArtFormat.Bc1 ? 8u : 16u) != 0)
                throw new ArgumentException("BC art must start at a multiple of its block size.", nameof(byteOffset));
        }
        Hash = key.Hash;
        ByteOffset = byteOffset;
        Width = (uint)key.Width;
        Height = (uint)key.Height;
        ArtWidth = artWidth;
        ArtHeight = artHeight;
        ArtFormat = artFormat;
        _reserved = 0;
    }
}

/// <summary>Texture replacements read from a file when the game uploads them (plugin API level 15). A texture shows as
/// the game drew it until its art is loaded, then changes at the next frame; the art is scaled to maxScale times the
/// texture's size (at most 2048). Like <see cref="TextureSwap"/>, packs are refused while texture swap is off.</summary>
public sealed unsafe class StreamedTexturePack : IDisposable
{
    private static readonly HashSet<StreamedTexturePack> Unowned = new();
    private static int _openCount;

    /// <summary>Packs open from every plugin (plugin API level 20). The overlay refuses a fifth.</summary>
    public static int OpenCount => Volatile.Read(ref _openCount);

    private uint _handle;
    private PluginLoadContext? _owner;

    private StreamedTexturePack(uint handle, PluginLoadContext? owner)
    {
        _handle = handle;
        _owner = owner;
    }

    /// <summary>Opens the pack file and its index. Returns null when the overlay refuses them; the reason is in the
    /// overlay log. The file is read until <see cref="Dispose"/>, and must not change meanwhile. At most 4 packs and
    /// 20000 textures per pack.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static StreamedTexturePack? Register(string path, ReadOnlySpan<StreamedTexture> textures, int maxScale = 4)
    {
        if (maxScale is < 2 or > 8)
            throw new ArgumentOutOfRangeException(nameof(maxScale));
        ArgumentException.ThrowIfNullOrEmpty(path);
        if (path.Contains('\0'))
            throw new ArgumentException("The path contains a null character.", nameof(path));
        if (Native.Api == null || textures.Length == 0)
            return null;

        var owner = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        var file = Encoding.UTF8.GetBytes(Path.GetFullPath(path) + "\0");
        uint handle;
        fixed (byte* p = file)
        fixed (StreamedTexture* rows = textures)
            handle = Native.Api->TexStreamOpen2(p, rows, (uint)textures.Length, (uint)maxScale);
        if (handle == 0)
            return null;

        var pack = new StreamedTexturePack(handle, owner);
        Interlocked.Increment(ref _openCount);
        if (owner == null)
            lock (Unowned)
                Unowned.Add(pack);
        else if (!owner.Track(pack))
        {
            pack.Dispose();
            return null;
        }
        return pack;
    }

    /// <summary>Stops matching new uploads; textures showing the pack's art get the game's pixels back at the next frame.</summary>
    public void Dispose()
    {
        var handle = Interlocked.Exchange(ref _handle, 0);
        if (handle == 0)
            return;
        if (Native.Api != null)
            Native.Api->TexStreamClose(handle);
        Interlocked.Decrement(ref _openCount);
        if (_owner == null)
            lock (Unowned)
                Unowned.Remove(this);
        _owner?.Forget(this);
        _owner = null;
    }
}
