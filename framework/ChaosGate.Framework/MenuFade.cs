using System.Numerics;

namespace ChaosGate;

// Fades the manager and the plugin settings windows while a slider is held, so the HUD it changes shows through them.
internal static unsafe class MenuFade
{
    private const float HeldItem = 0.9f;
    private static HoldFade _fade = new();
    private static string? _label;
    private static Vector2 _at;

    // Set around sliders that change the manager itself.
    public static bool Exempt;

    public static float Alpha => _fade.Alpha;

#if CHAOSGATE_TEST
    private static readonly bool TestHold = Environment.GetEnvironmentVariable("CHAOSGATE_TEST_FADE") == "1";
#else
    private const bool TestHold = false;
#endif

    // Before any plugin draw.
    public static void NewFrame()
    {
        Exempt = false;
        var on = Native.Api->MenuOpen() != 0 && Style.Settings.FadeWhileAdjusting && Native.Api->GameFocused() != 0;
        var down = on && Keys.LeftButtonDown;
#if CHAOSGATE_TEST
        if (TestHold)
            on = down = Native.Api->MenuOpen() != 0;
#endif
        _fade.Step(on, down, Perf.Ms(Perf.Now));
        // Kept through the return ramp, so the held slider does not dip on release.
        if (!_fade.Holding && _fade.Alpha >= 1f)
            _label = null;
#if CHAOSGATE_TEST
        if (TestHold && on && _label == null)
            _fade.Pressed = true;
#endif
    }

    // The held slider is found again by label and position, since its ImGui id is not exposed.
    public static bool Lift(string label)
    {
        if (_label == null || _fade.Alpha >= 1f || !string.Equals(label, _label, StringComparison.Ordinal)
            || Vector2.DistanceSquared(Ui.CursorScreenPos, _at) > 1f)
            return false;
        Ui.PushStyleVar(StyleVar.Alpha, MathF.Max(HeldItem, _fade.Alpha));
        return true;
    }

    public static void After(string label, bool lifted)
    {
        if (lifted)
            Ui.PopStyleVar();
        if (!_fade.Pressed || Exempt || _fade.Holding || !(TestHold || Ui.IsItemHovered()))
            return;
        _label = label;
        _at = Ui.ItemRectMin;
        _fade.Hold(Perf.Ms(Perf.Now));
    }
}
