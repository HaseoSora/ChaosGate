using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;

namespace ChaosGate;

/// <summary>Identifies an exact RGBA8 UNORM upload and its straight-alpha RGBA8 art in a raw pixel file.</summary>
[StructLayout(LayoutKind.Sequential)]
public readonly struct StreamedTexture
{
    public readonly ulong Hash, ByteOffset;
    public readonly uint Width, Height, ArtWidth, ArtHeight;

    public StreamedTexture(TextureKey key, ulong byteOffset, uint artWidth, uint artHeight)
    {
        if (key.Width <= 0 || key.Height <= 0 || key.Match != TextureMatch.Exact || key.Format is not (0 or 37))
            throw new ArgumentException("An exact RGBA8 UNORM texture key is required.", nameof(key));
        Hash = key.Hash;
        ByteOffset = byteOffset;
        Width = (uint)key.Width;
        Height = (uint)key.Height;
        ArtWidth = artWidth;
        ArtHeight = artHeight;
    }
}

/// <summary>Provides file-backed texture replacements on Vulkan and DX12 (plugin API level 15).</summary>
public sealed unsafe class StreamedTexturePack : IDisposable
{
    private uint _handle;
    private readonly PluginLoadContext? _owner;

    private StreamedTexturePack(uint handle, PluginLoadContext? owner)
    {
        _handle = handle;
        _owner = owner;
    }

    /// <summary>Registers a raw RGBA8 file and its atlas index. Returns null if the renderer, file, index or
    /// resource limits prevent registration. The file must remain available until disposal.</summary>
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
        var fullPath = Path.GetFullPath(path);
        uint handle;
        fixed (char* filename = fullPath)
        fixed (StreamedTexture* rows = textures)
            handle = Native.Api->TexStreamOpen(filename, rows, (uint)textures.Length, (uint)maxScale);
        if (handle == 0)
            return null;

        var pack = new StreamedTexturePack(handle, owner);
        if (owner != null && !owner.Track(pack))
        {
            pack.Dispose();
            return null;
        }
        return pack;
    }

    /// <summary>Stops matching new uploads and restores originals for images the layer still holds.</summary>
    public void Dispose()
    {
        uint handle = Interlocked.Exchange(ref _handle, 0);
        if (handle == 0)
            return;
        _owner?.Forget(this);
        if (Native.Api != null)
            Native.Api->TexStreamClose(handle);
    }
}
