using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;

namespace ChaosGate;

public enum PostFilterKind
{
    Off = 0,
    Scanlines = 1,
    LottesFast = 2,
    /// <summary>A RetroArch .slangp preset run through librashader (API level 19); see <see cref="PostFilterSettings.PresetPath"/>.</summary>
    Preset = 3,
}

/// <summary>Where a preset draws: over the game's picture, or over the whole window (for presets with a bezel).</summary>
public enum PostFilterArea { Picture = 0, Window = 1 }

/// <summary>Grid CRT Lottes Fast and presets read the picture through, as the game's "CRT resolution" option.</summary>
public enum PostFilterResolution { Grid512x448 = 0, Grid1024x896 = 1, Full = 2 }

public enum PostFilterStatus
{
    Off = 0,
    Running = 1,
    /// <summary>The game's own CRT filter is on; this one waits until it is off again.</summary>
    GameFilterOn = 2,
    /// <summary>Not available on this renderer.</summary>
    Unsupported = 3,
    /// <summary>Stopped after a renderer error, until the filter is set off and on again or the game remakes its swapchain.</summary>
    Failed = 4,
    /// <summary>Another plugin owns the filter.</summary>
    OtherPlugin = 5,
    /// <summary>The game's CRT setting could not be read in this session, so the filter stays off.</summary>
    GameSettingUnknown = 6,
    /// <summary>The preset is being loaded and compiled; the frame is left as it is meanwhile.</summary>
    Preparing = 7,
}

/// <summary>Settings for <see cref="PostFilter"/>. Defaults are the game's own.</summary>
public struct PostFilterSettings
{
    public PostFilterSettings() { }

    public PostFilterKind Kind { get; set; } = PostFilterKind.Off;
    /// <summary>Scanlines: width of the dark part of each of the 224 lines, 0 to 1.</summary>
    public float ScanlineThickness { get; set; } = 0.35f;
    /// <summary>CRT Lottes Fast: scanline intensity 0 to 1, mask intensity 0 to 1, curvature 0 to 0.25, sharpness 1 to 3,
    /// corner rounding 0 to 11.</summary>
    public float Scanline { get; set; } = 0.5f;
    public float Mask { get; set; } = 0.5f;
    public float Curvature { get; set; } = 0.02f;
    public float Sharpness { get; set; } = 2.5f;
    public float Corners { get; set; } = 3f;
    public PostFilterResolution Resolution { get; set; } = PostFilterResolution.Grid512x448;
    /// <summary>After the filter: gain 0.5 to 2, saturation 0 to 2; 1 leaves the picture as it is.</summary>
    public float Gain { get; set; } = 1f;
    public float Saturation { get; set; } = 1f;
    /// <summary>Preset: the .slangp file. Compiled off the render thread; a failure leaves the frame as it is and
    /// <see cref="PostFilter.Message"/> says why.</summary>
    public string? PresetPath { get; set; }
    /// <summary>Preset: the folder holding librashader.dll; empty for the one ChaosGate ships.</summary>
    public string? LibraryFolder { get; set; }
    /// <summary>Preset: parameter values over the preset's own, applied without a recompile. Names the preset does not
    /// have are skipped.</summary>
    public IReadOnlyDictionary<string, float>? PresetParameters { get; set; }
    public PostFilterArea Area { get; set; } = PostFilterArea.Picture;
    /// <summary>Draws the filter after the plugin windows, so they are filtered too. Off (the default) draws it under
    /// them, over the game's picture only, as the game's own filter does. Any kind; API level 19.</summary>
    public bool FilterPluginWindows { get; set; }
}

/// <summary>A filter over the game's frame, drawn under the plugin windows unless
/// <see cref="PostFilterSettings.FilterPluginWindows"/> is set (API level 17; presets and window order level 19).
/// One plugin owns it at a time: the first to set it keeps it until it sets <see cref="PostFilterKind.Off"/>, calls
/// <see cref="Clear"/> or unloads. It never runs while the game's own CRT filter is on (<see cref="GameInfo.Crt"/>).</summary>
public static unsafe class PostFilter
{
    private static readonly object Lock = new();
    private static PluginLoadContext? _owner;
    private static bool _owned;
    private static NativePostFilter _pending;
    private static string? _preset, _library, _params;
    private static bool _dirty;

    /// <summary>Applies from the next frame. False when another plugin owns the filter.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static bool Set(PostFilterSettings settings)
    {
        var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        if (caller is { Released: true })
            return false;
        lock (Lock)
        {
            if (_owned && _owner != caller)
                return false;
            var off = settings.Kind == PostFilterKind.Off;
            _owned = !off;
            _owner = off ? null : caller;
            _pending = new NativePostFilter
            {
                Kind = off ? 0u : (uint)settings.Kind,
                Resolution = (uint)settings.Resolution,
                Thickness = settings.ScanlineThickness,
                Scanline = settings.Scanline,
                Mask = settings.Mask,
                Curvature = settings.Curvature,
                Sharpness = settings.Sharpness,
                Corners = settings.Corners,
                Gain = settings.Gain,
                Saturation = settings.Saturation,
                Area = (uint)settings.Area,
                Overlay = settings.FilterPluginWindows ? 1u : 0u,
            };
            _preset = off ? null : settings.PresetPath;
            _library = off ? null : settings.LibraryFolder;
            _params = off || settings.PresetParameters == null ? null : string.Join(";",
                settings.PresetParameters.Select(kv => kv.Key + "=" + kv.Value.ToString("R", System.Globalization.CultureInfo.InvariantCulture)));
            _dirty = true;
            return true;
        }
    }

    /// <summary>Turns the filter off if the calling plugin owns it.</summary>
    [MethodImpl(MethodImplOptions.NoInlining)]
    public static void Clear()
    {
        var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
        lock (Lock)
            if (_owned && _owner == caller)
                TurnOff();
    }

    /// <summary>What the filter does now, as the calling plugin sees it.</summary>
    public static PostFilterStatus Status
    {
        [MethodImpl(MethodImplOptions.NoInlining)]
        get
        {
            var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
            lock (Lock)
            {
                if (_owned && _owner != caller)
                    return PostFilterStatus.OtherPlugin;
                if (!_owned)
                    return PostFilterStatus.Off;
            }
            if (Native.Api == null)
                return PostFilterStatus.Off;
            var s = Native.Api->PostFilterStatus();
            return s <= 4 ? (PostFilterStatus)s : s == 5 ? PostFilterStatus.GameSettingUnknown : s == 6 ? PostFilterStatus.Preparing
                : PostFilterStatus.Off;
        }
    }

    /// <summary>The shaders that come with ChaosGate (CRT Lottes Fast, CRT Royale, Mega Bezel), in &lt;app&gt;\shaders.</summary>
    public static string ShadersFolder =>
        Path.GetFullPath(Path.Combine(Path.GetDirectoryName(typeof(PostFilter).Assembly.Location) ?? ".", "..", "shaders"));

    /// <summary>The preset's last status line (why it failed, or that it is loading), empty when there is none or the
    /// calling plugin does not own the filter.</summary>
    public static string Message
    {
        [MethodImpl(MethodImplOptions.NoInlining)]
        get
        {
            var caller = AssemblyLoadContext.GetLoadContext(Assembly.GetCallingAssembly()) as PluginLoadContext;
            lock (Lock)
                if (!_owned || _owner != caller)
                    return "";
            if (Native.Api == null)
                return "";
            var buf = stackalloc byte[512];
            Native.Api->PostFilterMessage(buf, 512);
            return new string((sbyte*)buf);
        }
    }

    private static void TurnOff()
    {
        _owned = false;
        _owner = null;
        _pending = default;
        _preset = _library = _params = null;
        _dirty = true;
    }

    internal static void Release(PluginLoadContext alc)
    {
        lock (Lock)
            if (_owned && _owner == alc)
                TurnOff();
    }

    // Render thread, once per frame after the plugin draws.
    internal static void Apply()
    {
        NativePostFilter p;
        string? preset, library, pars;
        lock (Lock)
        {
            if (!_dirty)
                return;
            _dirty = false;
            p = _pending;
            (preset, library, pars) = (_preset, _library, _params);
        }
        if (Native.Api == null)
            return;
        // The overlay copies the strings during the call.
        fixed (byte* pp = Utf8(preset), pl = Utf8(library), pq = Utf8(pars))
        {
            p.Preset = pp;
            p.Library = pl;
            p.Params = pq;
            Native.Api->PostFilterSet(&p, (uint)sizeof(NativePostFilter));
        }
    }

    private static byte[]? Utf8(string? s) => s == null ? null : System.Text.Encoding.UTF8.GetBytes(s + "\0");
}
