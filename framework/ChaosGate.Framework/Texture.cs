using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;

namespace ChaosGate;

/// <summary>An RGBA image uploaded to the overlay, drawn with <c>Draw.Image</c>.
/// Pixels are 8-bit RGBA in sRGB with straight (not premultiplied) alpha. Safe to create, update and dispose from any thread.
/// Textures a plugin has not disposed are freed when it unloads. API level 7.</summary>
public sealed unsafe class GameTexture : IDisposable
{
    /// <summary>Largest width or height accepted.</summary>
    public const int MaxSize = 2048;

    private uint _handle;
    private PluginLoadContext? _owner;

    public int Width { get; }
    public int Height { get; }
    public bool IsDisposed => _handle == 0;
    internal uint Handle => _handle;

    private GameTexture(uint handle, int width, int height, PluginLoadContext? owner)
    {
        _handle = handle;
        Width = width;
        Height = height;
        _owner = owner;
    }

    /// <summary>Uploads width x height pixels. stride is the bytes per row in rgba, 0 for width * 4.
    /// Returns null when the overlay refuses it (size over <see cref="MaxSize"/>, too many textures or too much memory)
    /// or the plugin has already been unloaded.
    /// The image appears from the next frame on.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static GameTexture? Create(int width, int height, ReadOnlySpan<byte> rgba, int stride = 0)
    {
        Check(width, height, rgba, stride);
        var owner = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        uint handle;
        fixed (byte* p = rgba)
            handle = Native.Api->TextureCreate((uint)width, (uint)height, p, (uint)stride);
        if (handle == 0)
            return null;
        var t = new GameTexture(handle, width, height, owner);
        if (owner != null && !owner.Track(t))
        {
            t.Dispose();
            return null;
        }
        return t;
    }

    /// <summary>Replaces all pixels; same size as created. False when the texture is gone.</summary>
    public bool Update(ReadOnlySpan<byte> rgba, int stride = 0)
    {
        Check(Width, Height, rgba, stride);
        var h = _handle;
        if (h == 0)
            return false;
        fixed (byte* p = rgba)
            return Native.Api->TextureUpdate(h, p, (uint)stride) != 0;
    }

    private static void Check(int width, int height, ReadOnlySpan<byte> rgba, int stride)
    {
        if (width <= 0 || height <= 0)
            throw new ArgumentOutOfRangeException(nameof(width), "width and height must be positive");
        var row = (long)width * 4;
        if (stride != 0 && stride < row)
            throw new ArgumentOutOfRangeException(nameof(stride), "stride is smaller than width * 4");
        var pitch = stride == 0 ? row : stride;
        if (rgba.Length < pitch * (height - 1) + row)
            throw new ArgumentException("rgba is smaller than the image", nameof(rgba));
    }

    public void Dispose()
    {
        var h = Interlocked.Exchange(ref _handle, 0);
        if (h == 0)
            return;
        Native.Api->TextureDestroy(h);
        _owner?.Forget(this);
        _owner = null;
        GC.SuppressFinalize(this);
    }

    ~GameTexture()
    {
        var h = Interlocked.Exchange(ref _handle, 0);
        if (h != 0 && Native.Api != null)
            Native.Api->TextureDestroy(h);
    }
}
