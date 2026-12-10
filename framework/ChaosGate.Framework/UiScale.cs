namespace ChaosGate;

internal static class UiScaleMath
{
    public const int MinPercent = 75;
    public const int MaxPercent = 200;
    public const int AutoMinPercent = 100;

    // 1080 lines = 100 %, in 5 % steps, never below 100 %; null while the window has no size (minimised).
    public static int? AutoPercent(float height)
    {
        if (!float.IsFinite(height) || height < 1f)
            return null;
        var steps = Math.Round(height * 20.0 / 1080.0, MidpointRounding.AwayFromZero);
        return (int)Math.Clamp(steps, AutoMinPercent / 5, MaxPercent / 5) * 5;
    }

    // No stored flag: an untouched 100 % is Auto, any other value is manual.
    public static bool IsAuto(bool? stored, float scale) => stored ?? scale == 1f;

    public static float Manual(float scale) => Math.Clamp(scale, MinPercent / 100f, MaxPercent / 100f);
}
