using System.Numerics;

namespace ChaosGate;

/// <summary>The game's "CRT preset" option.</summary>
public enum CrtKind { Off = 0, BasicScanlines = 1, Royale = 2, LottesFast = 3 }

/// <summary>The game's picture shape: original 4:3, widescreen 16:9 or stretched to the window.</summary>
public enum CrtAspect { Original = 0, Widescreen = 1, Stretch = 2 }

/// <summary>The game's shader controls, as its Options menu sets them.</summary>
public readonly struct CrtControls
{
    internal unsafe CrtControls(float* v)
    {
        RoyaleScanline = v[0]; RoyaleBeam = v[1]; RoyaleGlow = v[2]; RoyaleMask = v[3];
        LottesScanline = v[4]; LottesMask = v[5]; LottesCurve = v[6]; CrtResolution = v[7];
        RoyaleFilter = v[8]; RoyaleBorderWidth = v[9]; RoyaleBorderDarkness = v[10]; RoyaleBloom = v[11];
        LottesSharpness = v[12]; LottesCorners = v[13];
    }

    public float RoyaleScanline { get; }
    public float RoyaleBeam { get; }
    public float RoyaleGlow { get; }
    public float RoyaleMask { get; }
    public float LottesScanline { get; }
    public float LottesMask { get; }
    public float LottesCurve { get; }
    /// <summary>0: 512x448, 1: 1024x896, 2: full resolution.</summary>
    public float CrtResolution { get; }
    public float RoyaleFilter { get; }
    public float RoyaleBorderWidth { get; }
    public float RoyaleBorderDarkness { get; }
    public float RoyaleBloom { get; }
    public float LottesSharpness { get; }
    public float LottesCorners { get; }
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
    /// <summary>The game's image_filter setting as stored; 0 is off.</summary>
    public int ImageFilter { get; init; }
    /// <summary>True for image_filter 3, the FXAA entry.</summary>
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
            return new CrtFilter
            {
                Available = true,
                Kind = (CrtKind)s.Kind,
                ScanlineThickness = s.Thickness,
                Gain = s.Gain,
                Saturation = s.Saturation,
                Aspect = (CrtAspect)s.Aspect,
                Resolution = (int)s.CrtResolution,
                ImageFilter = s.ImageFilter,
                Fxaa = s.ImageFilter == 3,
                PicturePos = s.PicturePos,
                PictureSize = s.PictureSize,
                Controls = new CrtControls(s.Controls),
            };
        }
    }
}
