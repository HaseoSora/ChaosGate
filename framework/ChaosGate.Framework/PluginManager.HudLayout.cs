namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for the HUD layout hooks from the next game start, or withdraws the request (API level 23).
    /// <see cref="HudLayout.Set"/> moves the game's HUD only while they are on. Disabling, updating or uninstalling
    /// withdraws it. Render thread only. True when they will be on.</summary>
    public bool RequestHudLayout(bool wanted) => PluginManager.RequestHudLayout(Manifest.InternalName, wanted);
}

internal static partial class PluginManager
{
    // What the overlay read from overlay.ini at this game start, and what the next start will read.
    // Matches kAvailable in overlay/src/hudlayout.cpp.
    private const bool HudLayoutAvailable = false;
    private static bool _hlNow, _hlNext, _hlKnown;
    private static string? _hlError;
    private static readonly HashSet<string> HlAsked = new(StringComparer.OrdinalIgnoreCase);

    public const string HudLayoutOnText = "Restart the game to turn HUD layout on.";
    public const string HudLayoutOffText = "Restart the game to turn HUD layout off.";

    // Render thread, first frame: the overlay has already read overlay.ini for this start.
    private static void ReadHudLayoutNow()
    {
        try { _hlNow = HudLayoutAvailable && OverlayIni.HudLayout(OverlayIniPath); }
        catch (Exception ex) { Host.Log("HUD layout setting not read: " + ex.Message); }
    }

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestHudLayout(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        if (wanted)
            HlAsked.Add(name);
        var had = State.HudLayout.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _hlKnown && _hlError == null)
            return _hlNext;
        if (wanted != had)
        {
            State.HudLayout.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.HudLayout.Add(name);
            SaveState();
        }
        return SyncHudLayout();
    }

    public static string? HudLayoutRestart(PluginEntry e)
    {
        if (e.Installed == null || _hlNext == _hlNow)
            return null;
        var requested = State.HudLayout.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase);
        if (_hlNext)
            return e.Loaded && requested ? HudLayoutOnText : null;
        return HlAsked.Contains(e.InternalName) || requested ? HudLayoutOffText : null;
    }

    // Brings overlay.ini [hudlayout] enabled in line with the requests; returns whether it will be on at the next start.
    public static bool SyncHudLayout()
    {
        var wanted = HudLayoutAvailable && State.HudLayout.Any(CountsForUltrawide);
        try
        {
            var changed = OverlayIni.SyncHudLayout(OverlayIniPath, wanted);
            if (changed || (_hlKnown ? wanted != _hlNext : wanted))
                Host.Log($"HUD layout {(wanted ? "on" : "off")} from the next game start");
            if (wanted != _hlNext)
                StatusChanged();
            _hlNext = wanted;
            _hlKnown = true;
            _hlError = null;
            return wanted;
        }
        catch (Exception ex)
        {
            if (_hlError != ex.Message)
                Host.Log("HUD layout setting not saved: " + ex.Message);
            _hlError = ex.Message;
            return _hlKnown && _hlNext;
        }
    }
}

// overlay.ini [hudlayout] enabled belongs to ChaosGate: 1 while a plugin asks for it, absent otherwise.
internal static partial class OverlayIni
{
    public const string HudLayoutSection = "hudlayout";

    public static bool HudLayout(string path) => GetPrivateProfileIntW(HudLayoutSection, "enabled", 0, path) == 1;

    // True when the file changed. Throws IOException when it cannot be written.
    public static bool SyncHudLayout(string path, bool on)
    {
        var buffer = new char[16];
        var n = GetPrivateProfileStringW(HudLayoutSection, "enabled", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        if (current == (on ? "1" : ""))
            return false;
        Write(path, HudLayoutSection, "enabled", on ? "1" : null);
        return true;
    }
}
