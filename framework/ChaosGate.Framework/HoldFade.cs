namespace ChaosGate;

// Menu alpha while a slider is held: full for DelayMs, so a click does not flash the menu, then a RampMs fade to Faded,
// and a RampMs return on release. No native calls, so tests can link this file alone.
internal struct HoldFade
{
    public const float Faded = 0.2f;
    public const long DelayMs = 150, RampMs = 100;

    public float Alpha;
    // The button went down this frame.
    public bool Pressed;
    private bool _down;
    private long _since, _last;

    public HoldFade() => Alpha = 1f;

    public readonly bool Holding => _since != 0;

    // Once per frame. on: menu open, fade setting on and the game window in front.
    public void Step(bool on, bool down, long nowMs)
    {
        down &= on;
        Pressed = down && !_down;
        _down = down;
        if (!down)
            _since = 0;
        var dt = _last == 0 ? 0 : Math.Clamp(nowMs - _last, 0, RampMs);
        _last = nowMs;
        if (!on)
        {
            Alpha = 1f;
            return;
        }
        var target = _since != 0 && nowMs - _since >= DelayMs ? Faded : 1f;
        var step = (1f - Faded) * dt / RampMs;
        Alpha = target < Alpha ? MathF.Max(target, Alpha - step) : MathF.Min(target, Alpha + step);
    }

    // A slider took the press; the hold lasts until the button goes up.
    public void Hold(long nowMs)
    {
        if (_since == 0)
            _since = Math.Max(nowMs, 1);
    }
}
