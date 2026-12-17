namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for ultrawide from the next game start, or withdraws the request (API level 22). Disabling, updating
    /// or uninstalling withdraws it. Render thread only. True when ultrawide will be on.</summary>
    public bool RequestUltrawide(bool wanted) => PluginManager.RequestUltrawide(Manifest.InternalName, wanted);
}

internal static partial class PluginManager
{
    // What the overlay read from overlay.ini at this game start, and what the next start will read.
    private static bool _uwNow, _uwNext, _uwKnown;
    private static string? _uwError;

    // Plugins that asked for ultrawide at any point this session, so a withdrawn request still explains the restart.
    private static readonly HashSet<string> UwAsked = new(StringComparer.OrdinalIgnoreCase);

    public const string UltrawideOnText = "Restart the game to turn ultrawide on.";
    public const string UltrawideOffText = "Restart the game to turn ultrawide off.";

    // Render thread, first frame: the overlay has already read overlay.ini for this start.
    private static void ReadUltrawideNow()
    {
        try { _uwNow = OverlayIni.Ultrawide(OverlayIniPath); }
        catch (Exception ex) { Host.Log("ultrawide setting not read: " + ex.Message); }
    }

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestUltrawide(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        if (wanted)
            UwAsked.Add(name);
        var had = State.Ultrawide.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _uwKnown && _uwError == null)
            return _uwNext;
        if (wanted != had)
        {
            State.Ultrawide.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.Ultrawide.Add(name);
            SaveState();
        }
        return SyncUltrawide();
    }

    private static bool CountsForUltrawide(string name) =>
        Entries.TryGetValue(name, out var e) && e.Installed != null && e.Error == null
        && HoldOf(e) == null && IsEnabled(e) && Accepts(e.Installed.ApiLevel);

    public static string? UltrawideRestart(PluginEntry e)
    {
        if (_uwNext == _uwNow || e.Installed == null)
            return null;
        if (_uwNext)
            return e.Loaded && State.Ultrawide.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase) ? UltrawideOnText : null;
        return UwAsked.Contains(e.InternalName) || State.Ultrawide.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase) ? UltrawideOffText : null;
    }

    // Brings overlay.ini [ultrawide] enabled in line with the requests; returns whether ultrawide will be on at the next start.
    public static bool SyncUltrawide()
    {
        var wanted = State.Ultrawide.Any(CountsForUltrawide);
        try
        {
            var changed = OverlayIni.SyncUltrawide(OverlayIniPath, wanted);
            if (changed || !_uwKnown || wanted != _uwNext)
                Host.Log($"ultrawide {(wanted ? "on" : "off")} from the next game start");
            if (wanted != _uwNext)
                StatusChanged();
            _uwNext = wanted;
            _uwKnown = true;
            _uwError = null;
            return wanted;
        }
        catch (Exception ex)
        {
            if (_uwError != ex.Message)
                Host.Log("ultrawide setting not saved: " + ex.Message);
            _uwError = ex.Message;
            return _uwKnown && _uwNext;
        }
    }
}

// overlay.ini [ultrawide] enabled belongs to ChaosGate: 1 while a plugin asks for it, absent otherwise.
internal static partial class OverlayIni
{
    public const string UltrawideSection = "ultrawide";

    public static bool Ultrawide(string path) => GetPrivateProfileIntW(UltrawideSection, "enabled", 0, path) == 1;

    // True when the file changed. Throws IOException when it cannot be written.
    public static bool SyncUltrawide(string path, bool on)
    {
        var buffer = new char[16];
        var n = GetPrivateProfileStringW(UltrawideSection, "enabled", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        var target = on ? "1" : "";
        if (current == target)
            return false;
        Write(path, UltrawideSection, "enabled", on ? "1" : null);
        return true;
    }
}
