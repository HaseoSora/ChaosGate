using System.Numerics;

namespace ChaosGate;

/// <summary>The game's "CRT preset" option.</summary>
public enum CrtKind { Off = 0, BasicScanlines = 1, Royale = 2, LottesFast = 3 }

/// <summary>The game's picture shape: original 4:3, widescreen 16:9 or stretched to the window.</summary>
public enum CrtAspect { Original = 0, Widescreen = 1, Stretch = 2 }

/// <summary>The game's shader controls, as its Options menu sets them.</summary>
public readonly struct CrtControls
{
    private readonly float[] _v;
    internal CrtControls(float[] v) => _v = v;
    private float At(int i) => _v != null && i < _v.Length ? _v[i] : 0f;

    public float RoyaleScanline => At(0);
    public float RoyaleBeam => At(1);
    public float RoyaleGlow => At(2);
    public float RoyaleMask => At(3);
    public float LottesScanline => At(4);
    public float LottesMask => At(5);
    public float LottesCurve => At(6);
    /// <summary>0: 512x448, 1: 1024x896, 2: full resolution.</summary>
    public float CrtResolution => At(7);
    public float RoyaleFilter => At(8);
    public float RoyaleBorderWidth => At(9);
    public float RoyaleBorderDarkness => At(10);
    public float RoyaleBloom => At(11);
    public float LottesSharpness => At(12);
    public float LottesCorners => At(13);
}

/// <summary>The game's CRT filter settings, read from the game every frame (API level 17). Read only.</summary>
public readonly struct CrtFilter
{
    /// <summary>False until the game's renderer exists, or when this client build is not recognised.</summary>
    public bool Available { get; init; }
    public CrtKind Kind { get; init; }
    /// <summary>Basic scanlines: width of the dark part of each line, 0 to 1.</summary>
    public float ScanlineThickness { get; init; }
    public float Gain { get; init; }
    public float Saturation { get; init; }
    public CrtAspect Aspect { get; init; }
    /// <summary>0: 512x448, 1: 1024x896, 2: full resolution.</summary>
    public int Resolution { get; init; }
    public bool Fxaa { get; init; }
    /// <summary>Where the game's picture sits in the window, in window coordinates.</summary>
    public Vector2 PicturePos { get; init; }
    public Vector2 PictureSize { get; init; }
    public CrtControls Controls { get; init; }
}

public sealed unsafe partial class GameInfo
{
    /// <summary>The game's CRT filter (API level 17). HUD windows (<see cref="UiLayer.Hud"/>) already follow it.</summary>
    public CrtFilter Crt
    {
        get
        {
            if (Native.Api == null)
                return default;
            NativeCrtState s;
            if (Native.Api->CrtState(&s, (uint)sizeof(NativeCrtState)) == 0)
                return default;
            var controls = new float[14];
            for (var i = 0; i < controls.Length; i++)
                controls[i] = s.Controls[i];
            return new CrtFilter
            {
                Available = true,
                Kind = (CrtKind)s.Kind,
                ScanlineThickness = s.Thickness,
                Gain = s.Gain,
                Saturation = s.Saturation,
                Aspect = (CrtAspect)s.Aspect,
                Resolution = (int)s.CrtResolution,
                Fxaa = s.ImageFilter == 3,
                PicturePos = s.PicturePos,
                PictureSize = s.PictureSize,
                Controls = new CrtControls(controls),
            };
        }
    }
}
