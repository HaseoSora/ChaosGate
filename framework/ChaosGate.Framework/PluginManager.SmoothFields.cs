namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for Smooth Fields from the next game start, or withdraws the request (API level 24). Vulkan only.
    /// Disabling, updating or uninstalling withdraws it. Render thread only. True when it will be on.</summary>
    public bool RequestSmoothFields(bool wanted) => PluginManager.RequestSmoothFields(Manifest.InternalName, wanted);
}

internal static partial class PluginManager
{
    // What the overlay read from overlay.ini at this game start, and what the next start will read.
    // Matches kAvailable in overlay/src/smoothfields.cpp.
    private const bool SmoothFieldsAvailable = true;
    private static bool _sfNow, _sfNext, _sfKnown;
    private static string? _sfError;
    private static readonly HashSet<string> SfAsked = new(StringComparer.OrdinalIgnoreCase);

    public const string SmoothFieldsOnText = "Restart the game to turn Smooth Fields on.";
    public const string SmoothFieldsOffText = "Restart the game to turn Smooth Fields off.";

    // Render thread, first frame: the overlay has already read overlay.ini for this start.
    private static void ReadSmoothFieldsNow()
    {
        try { _sfNow = SmoothFieldsAvailable && OverlayIni.SmoothFields(OverlayIniPath); }
        catch (Exception ex) { Host.Log("smooth fields setting not read: " + ex.Message); }
    }

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestSmoothFields(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        if (wanted)
            SfAsked.Add(name);
        var had = State.SmoothFields.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _sfKnown && _sfError == null)
        {
            // A plugin asks again after writing its settings, so they reach the overlay live.
            PushSmoothFieldsLive(_sfNext);
            return _sfNext;
        }
        if (wanted != had)
        {
            State.SmoothFields.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.SmoothFields.Add(name);
            SaveState();
        }
        return SyncSmoothFields();
    }

    // The overlay's pipeline hooks are in when a plugin asked at this start (overlay.ini enabled=1), and then on, off
    // and settings apply live (the overlay and this framework ship together; the API version check refuses any other pair).
    private static unsafe bool SmoothFieldsLive => SmoothFieldsAvailable && _sfNow && Native.Api != null && Native.Api->SmoothFieldsSet != null;

    // Render thread. Sends on/off and overlay.ini [smoothfields] taps and softness to the overlay.
    private static unsafe void PushSmoothFieldsLive(bool on)
    {
        if (!SmoothFieldsLive)
            return;
        var (taps, softness) = OverlayIni.SmoothFieldsTuning(OverlayIniPath);
        Native.Api->SmoothFieldsSet(on ? (byte)1 : (byte)0, taps, softness);
    }

    public static string? SmoothFieldsRestart(PluginEntry e)
    {
        // Neither off nor on again needs a restart while the hooks are in.
        if (SmoothFieldsLive)
            return null;
        if (e.Installed == null || _sfNext == _sfNow)
            return null;
        var requested = State.SmoothFields.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase);
        if (_sfNext)
            return e.Loaded && requested ? SmoothFieldsOnText : null;
        return SfAsked.Contains(e.InternalName) || requested ? SmoothFieldsOffText : null;
    }

    // Brings overlay.ini [smoothfields] enabled in line with the requests; returns whether it will be on at the next start.
    public static bool SyncSmoothFields()
    {
        var wanted = SmoothFieldsAvailable && State.SmoothFields.Any(CountsForUltrawide);
        try
        {
            var changed = OverlayIni.SyncSmoothFields(OverlayIniPath, wanted);
            PushSmoothFieldsLive(wanted);
            if (changed || (_sfKnown ? wanted != _sfNext : wanted))
                Host.Log($"smooth fields {(wanted ? "on" : "off")}{(SmoothFieldsLive ? "" : " from the next game start")}");
            if (wanted != _sfNext)
                StatusChanged();
            _sfNext = wanted;
            _sfKnown = true;
            _sfError = null;
            return wanted;
        }
        catch (Exception ex)
        {
            if (_sfError != ex.Message)
                Host.Log("smooth fields setting not saved: " + ex.Message);
            _sfError = ex.Message;
            return _sfKnown && _sfNext;
        }
    }
}

// overlay.ini [smoothfields] enabled belongs to ChaosGate: 1 while a plugin asks for it, absent otherwise.
internal static partial class OverlayIni
{
    public const string SmoothFieldsSection = "smoothfields";

    public static bool SmoothFields(string path) => GetPrivateProfileIntW(SmoothFieldsSection, "enabled", 0, path) == 1;

    // taps= (default 4) and softness= (default 1), as the plugin wrote them.
    public static (int Taps, float Softness) SmoothFieldsTuning(string path)
    {
        var taps = (int)GetPrivateProfileIntW(SmoothFieldsSection, "taps", 4, path);
        var buffer = new char[32];
        var n = GetPrivateProfileStringW(SmoothFieldsSection, "softness", "1", buffer, (uint)buffer.Length, path);
        if (!float.TryParse(new string(buffer, 0, (int)n), System.Globalization.NumberStyles.Float,
                System.Globalization.CultureInfo.InvariantCulture, out var softness))
            softness = 1f;
        return (taps, softness);
    }

    // True when the file changed. Throws IOException when it cannot be written.
    public static bool SyncSmoothFields(string path, bool on)
    {
        var buffer = new char[16];
        var n = GetPrivateProfileStringW(SmoothFieldsSection, "enabled", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        if (current == (on ? "1" : ""))
            return false;
        Write(path, SmoothFieldsSection, "enabled", on ? "1" : null);
        return true;
    }
}
