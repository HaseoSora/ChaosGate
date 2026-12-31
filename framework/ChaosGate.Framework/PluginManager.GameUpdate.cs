namespace ChaosGate;

// One notice for all plugins that are off because they do not fit this game version.
internal static unsafe partial class PluginManager
{
    // Plugins find out one after the other in the first seconds.
    private const double OffSettle = 4, OffLife = 14;
    private static double _offNext, _offSince = -1;
    private static int _offCount;

    /// <summary>Render thread, every frame; looks once a second. A plugin with an update on offer is named by the update notice instead.</summary>
    public static void TellOff()
    {
        var now = Native.Api->Time();
        if (now < _offNext || !Started)
            return;
        _offNext = now + 1;
        var n = 0;
        foreach (var e in Entries.Values)
        {
            if (!DoesNotFit(e))
                e.OffTold = false;
            else if (!e.OffTold && !e.UpdateAvailable)
                n++;
        }
        if (n != _offCount || n == 0)
        {
            _offCount = n;
            _offSince = now;
            return;
        }
        if (now - _offSince < OffSettle)
            return;
        var off = Entries.Values.Where(e => DoesNotFit(e) && !e.OffTold && !e.UpdateAvailable).OrderBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase).ToList();
        foreach (var e in off)
        {
            e.OffTold = true;
            Host.Log($"{e.InternalName} {e.Installed?.Version}: does not fit client '{ClientVersionText}': {e.UpdateText ?? WaitingText}");
        }
        _offCount = 0;
        Notifications.Add("Epitaph was updated", OffText(off.Select(e => e.Display.Name).ToList()), NotifyKind.Warning, OffLife);
    }

    private static bool DoesNotFit(PluginEntry e) => e.UpdateText != null || (HoldOf(e)?.Text == WaitingText && IsEnabled(e));

    internal static string OffText(IReadOnlyList<string> names)
    {
        const int most = 8;
        if (names.Count == 1)
            return $"{names[0]} is off until it gets an update.";
        var last = names.Count > most ? $"{names.Count - most + 1} more" : names[^1];
        return $"{string.Join(", ", names.Take(Math.Min(names.Count, most) - 1))} and {last} are off until they get an update.";
    }
}
