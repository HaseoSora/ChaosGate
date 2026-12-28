namespace ChaosGate;

/// <summary>What became of a plugin's cel shading request (API level 26).</summary>
public enum CelShadingRequestState
{
    /// <summary>The plugin did not ask, or its request does not count now.</summary>
    None,
    /// <summary>Cel shading will be on at the next game start.</summary>
    On,
    /// <summary>overlay.ini could not be written; the next request tries again.</summary>
    NotSaved,
    /// <summary>Fragment Ultrawide is on, and cel shading works with it on Vulkan only.</summary>
    NeedsVulkan,
}

public sealed partial class PluginContext
{
    /// <summary>Asks for Inkwell's shading from the next game start, or withdraws it (API level 25). Render thread only.
    /// True when it will be on; with Fragment Ultrawide that needs the Vulkan overlay.</summary>
    public bool RequestCelShading(bool wanted) => PluginManager.RequestCelShading(Manifest.InternalName, wanted);

    /// <summary>Why <see cref="RequestCelShading"/> answered as it did (API level 26). Render thread only.</summary>
    public CelShadingRequestState CelShadingRequest => PluginManager.CelShadingRequest(Manifest.InternalName);
}

internal static partial class PluginManager
{
    // What the overlay read from overlay.ini at this game start, and what the next start will read.
    private static bool _csNow, _csNext, _csKnown;
    private static string? _csError;

    public const string CelShadingOnText = "Restart the game to turn cel shading on.";

    // Render thread, first frame: the overlay has already read overlay.ini for this start.
    private static void ReadCelShadingNow()
    {
        try { _csNow = OverlayIni.CelShading(OverlayIniPath) && (WideCelSupported || !OverlayIni.Ultrawide(OverlayIniPath)); }
        catch (Exception ex) { Host.Log("cel shading setting not read: " + ex.Message); }
    }

    [System.Runtime.InteropServices.DllImport("chaosgate_overlay.dll", ExactSpelling = true)]
    private static extern int CgWideCelVulkan();

    private static readonly Lazy<bool> WideCel = new(() =>
    {
        try { return CgWideCelVulkan() != 0; }
        catch (EntryPointNotFoundException) { return false; }
        catch (DllNotFoundException) { return false; }
    });
    private static bool WideCelSupported => WideCel.Value;
    private static bool CelShadingNext => _csNext && (WideCelSupported || !State.Ultrawide.Any(CountsForUltrawide));

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestCelShading(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        var had = State.CelShading.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _csKnown && _csError == null)
            return CelShadingNext;
        if (wanted != had)
        {
            State.CelShading.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.CelShading.Add(name);
            SaveState();
        }
        SyncCelShading();
        return CelShadingNext;
    }

    public static CelShadingRequestState CelShadingRequest(string name) =>
        !OnRenderThread(name) ? CelShadingRequestState.None
        : _csError != null ? CelShadingRequestState.NotSaved
        : !_csNext || !State.CelShading.Contains(name, StringComparer.OrdinalIgnoreCase) ? CelShadingRequestState.None
        : CelShadingNext ? CelShadingRequestState.On : CelShadingRequestState.NeedsVulkan;

    // Turning it off needs no restart: without a style from the plugin the overlay changes nothing.
    public static string? CelShadingRestart(PluginEntry e) =>
        e.Loaded && !_csNow && CelShadingNext && State.CelShading.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase)
            ? CelShadingOnText : null;

    // Brings overlay.ini [celshading] enabled in line with the requests.
    public static void SyncCelShading()
    {
        var wanted = State.CelShading.Any(CountsForUltrawide);
        try
        {
            var changed = OverlayIni.SyncCelShading(OverlayIniPath, wanted);
            if (changed || (_csKnown ? wanted != _csNext : wanted))
                Host.Log($"cel shading {(wanted ? "on" : "off")} from the next game start");
            if (wanted != _csNext)
                StatusChanged();
            _csNext = wanted;
            _csKnown = true;
            _csError = null;
        }
        catch (Exception ex)
        {
            if (_csError != ex.Message)
                Host.Log("cel shading setting not saved: " + ex.Message);
            _csError = ex.Message;
        }
    }
}

// overlay.ini [celshading] enabled belongs to ChaosGate: 1 while a plugin asks for it, absent otherwise.
internal static partial class OverlayIni
{
    public const string CelShadingSection = "celshading";

    public static bool CelShading(string path) => GetPrivateProfileIntW(CelShadingSection, "enabled", 0, path) == 1;

    // True when the file changed. Throws IOException when it cannot be written.
    public static bool SyncCelShading(string path, bool on)
    {
        var buffer = new char[16];
        var n = GetPrivateProfileStringW(CelShadingSection, "enabled", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        if (current == (on ? "1" : ""))
            return false;
        Write(path, CelShadingSection, "enabled", on ? "1" : null);
        return true;
    }
}
