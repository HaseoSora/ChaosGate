using System.Diagnostics;
using System.Text;

namespace ChaosGate;

// Frame timing counters, summed on the render thread and written to the log once a minute.
internal static class Perf
{
    internal struct Section
    {
        public long Ticks, Max;
        public int Count;

        public void Add(long ticks)
        {
            Ticks += ticks;
            if (ticks > Max)
                Max = ticks;
            Count++;
        }

        public readonly string Text(string name) =>
            Count == 0 ? $"{name} 0" : $"{name} {Count} avg {Us(Ticks / Count)} us max {Us(Max)} us";
    }

    public static Section Frame, Menu, Toasts, Tick, Errors, Maintain;
    public static long FrameBytes, FrameBytesMax;

    // Ui.U text cache.
    public static long TextHits, TextMisses, TextLong, TextClears;

    private static long _next;
    private static int _gc0, _gc1, _gc2;
    private static TimeSpan _pause;

    public static long Now => Stopwatch.GetTimestamp();

    public static long Us(long ticks) => ticks * 1_000_000 / Stopwatch.Frequency;

    public static long Ms(long ticks) => ticks * 1000 / Stopwatch.Frequency;

    public static long Bytes => GC.GetAllocatedBytesForCurrentThread();

    public static void EndFrame(long start, long bytes)
    {
        Frame.Add(Now - start);
        var b = Bytes - bytes;
        FrameBytes += b;
        if (b > FrameBytesMax)
            FrameBytesMax = b;
        var now = Environment.TickCount64;
        if (_next == 0)
        {
            _next = now + 60000;
            _gc0 = GC.CollectionCount(0);
            _gc1 = GC.CollectionCount(1);
            _gc2 = GC.CollectionCount(2);
            _pause = GC.GetTotalPauseDuration();
            return;
        }
        if (now < _next)
            return;
        _next = now + 60000;
        Write();
    }

    private static void Write()
    {
        var n = Math.Max(Frame.Count, 1);
        Host.Log($"perf: managed frames in the last minute: {Frame.Count}, avg {Us(Frame.Ticks / n)} us, max {Us(Frame.Max)} us, "
                 + $"allocated avg {FrameBytes / n} B, max {FrameBytesMax} B; {Menu.Text("menu")}; {Toasts.Text("notifications")}; "
                 + $"{Tick.Text("tick")}; {Errors.Text("error file")}; {Maintain.Text("root maintain")}");
        int g0 = GC.CollectionCount(0), g1 = GC.CollectionCount(1), g2 = GC.CollectionCount(2);
        var pause = GC.GetTotalPauseDuration();
        Host.Log($"perf: GC in the last minute: {g0 - _gc0} gen0, {g1 - _gc1} gen1, {g2 - _gc2} gen2, {(long)(pause - _pause).TotalMilliseconds} ms paused; "
                 + $"text cache {TextHits} hits, {TextMisses} misses, {TextLong} long, {TextClears} clears");
        (_gc0, _gc1, _gc2, _pause) = (g0, g1, g2, pause);
        // Before Ready the start worker owns Entries.
        var draws = new System.Text.StringBuilder();
        foreach (var e in PluginManager.Ready ? PluginManager.Entries.Values : Enumerable.Empty<PluginEntry>())
        {
            if (e.PerfDraws == 0)
                continue;
            draws.Append(draws.Length == 0 ? "" : "; ").Append($"{e.InternalName} {Us(e.PerfTicks / e.PerfDraws)}/{Us(e.PerfMax)} us {e.PerfBytes / e.PerfDraws}/{e.PerfBytesMax} B");
            e.PerfDraws = 0;
            e.PerfTicks = e.PerfMax = e.PerfBytes = e.PerfBytesMax = 0;
        }
        if (draws.Length > 0)
            Host.Log("perf: plugin draws in the last minute, avg/max time and allocation: " + draws);
        Frame = Menu = Toasts = Tick = Errors = Maintain = default;
        FrameBytes = FrameBytesMax = 0;
        TextHits = TextMisses = TextLong = TextClears = 0;
    }

    public static (TimeSpan Time, long Methods) Jit =>
        (System.Runtime.JitInfo.GetCompilationTime(currentThread: true), System.Runtime.JitInfo.GetCompiledMethodCount(currentThread: true));

    private static readonly StringBuilder FirstDraws = new();

    public static void FirstDraw(PluginEntry e, long ticks, (TimeSpan Time, long Methods) jitBefore)
    {
        e.TimeFirstDraw = false;
        var jit = Jit;
        FirstDraws.Append(FirstDraws.Length == 0 ? "" : ", ").Append(e.InternalName).Append(' ').Append(Ms(ticks))
            .Append(" ms (JIT ").Append((long)(jit.Time - jitBefore.Time).TotalMilliseconds).Append(" ms, ")
            .Append(jit.Methods - jitBefore.Methods).Append(" methods)");
    }

    // One line once every plugin loaded at start has drawn, faulted or stopped.
    public static void LogFirstDraws()
    {
        if (FirstDraws.Length == 0 || !PluginManager.Started)
            return;
        foreach (var e in PluginManager.Active)
            if (e.TimeFirstDraw)
                return;
        Host.Log("perf: first plugin draws (JIT on the render thread): " + FirstDraws);
        FirstDraws.Clear();
    }

    public static void AddDraw(PluginEntry e, long ticks, long bytes)
    {
        e.PerfDraws++;
        e.PerfTicks += ticks;
        if (ticks > e.PerfMax)
            e.PerfMax = ticks;
        e.PerfBytes += bytes;
        if (bytes > e.PerfBytesMax)
            e.PerfBytesMax = bytes;
    }

    // Plugin start phases, written once.
    internal sealed class StartTimes
    {
        private readonly StringBuilder _phases = new();
        private readonly StringBuilder _loads = new();
        private long _at = Now;

        public void Phase(string name, string? detail = null)
        {
            var t = Now;
            _phases.Append(_phases.Length == 0 ? "" : ", ").Append(name).Append(' ').Append(Ms(t - _at)).Append(" ms");
            if (detail != null)
                _phases.Append(" (").Append(detail).Append(')');
            _at = t;
        }

        public void Restart() => _at = Now;

        public void Load(string name, long assemblyTicks, long initTicks) =>
            _loads.Append(_loads.Length == 0 ? "" : ", ").Append(name).Append(' ').Append(Ms(assemblyTicks)).Append('+').Append(Ms(initTicks)).Append(" ms");

        public string Phases => _phases.ToString();
        public string Loads => _loads.Length == 0 ? "none" : _loads.ToString();
    }
}
