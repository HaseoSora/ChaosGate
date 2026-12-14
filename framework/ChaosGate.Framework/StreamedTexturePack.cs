using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;

namespace ChaosGate;

/// <summary>One texture of a <see cref="StreamedTexturePack"/>: an exact RGBA8 UNORM key (format 37) and its art, a
/// tightly packed straight-alpha RGBA8 image of ArtWidth x ArtHeight at ByteOffset in the pack file, in the texture's
/// aspect ratio.</summary>
[StructLayout(LayoutKind.Sequential)]
public readonly struct StreamedTexture
{
    public readonly ulong Hash, ByteOffset;
    public readonly uint Width, Height, ArtWidth, ArtHeight;

    public StreamedTexture(TextureKey key, ulong byteOffset, uint artWidth, uint artHeight)
    {
        if (key.Width <= 0 || key.Height <= 0 || key.Match != TextureMatch.Exact || key.Format != 37)
            throw new ArgumentException("An exact key with format 37 (RGBA8 UNORM) is required.", nameof(key));
        if (artWidth == 0 || artHeight == 0)
            throw new ArgumentOutOfRangeException(nameof(artWidth), "The art size must be positive.");
        Hash = key.Hash;
        ByteOffset = byteOffset;
        Width = (uint)key.Width;
        Height = (uint)key.Height;
        ArtWidth = artWidth;
        ArtHeight = artHeight;
    }
}

/// <summary>Texture replacements read from a file when the game uploads them (plugin API level 15). A texture shows as
/// the game drew it until its art is loaded, then changes at the next frame; the art is scaled to maxScale times the
/// texture's size (at most 2048). Like <see cref="TextureSwap"/>, packs are refused while texture swap is off.</summary>
public sealed unsafe class StreamedTexturePack : IDisposable
{
    private static readonly HashSet<StreamedTexturePack> Unowned = new();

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
            handle = Native.Api->TexStreamOpen(p, rows, (uint)textures.Length, (uint)maxScale);
        if (handle == 0)
            return null;

        var pack = new StreamedTexturePack(handle, owner);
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
        if (_owner == null)
            lock (Unowned)
                Unowned.Remove(this);
        _owner?.Forget(this);
        _owner = null;
    }
}
