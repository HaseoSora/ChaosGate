namespace ChaosGate;

internal static partial class PluginManager
{
    public const string ContextPrefix = "plugin:";

    private static int _renderThread;
    private static bool _offThreadLogged;
    private static bool _texSwapNext;
    private static bool _texSwapKnown;
    private static string? _texSwapError;

    private static string OverlayIniPath => Path.Combine(Host.HomeDir, "overlay.ini");

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestTextureSwap(string name, bool wanted)
    {
        if (_renderThread == 0 || Environment.CurrentManagedThreadId != _renderThread)
        {
            if (!_offThreadLogged)
                Host.Log($"{name}: texture swap request ignored: not on the render thread");
            _offThreadLogged = true;
            return false;
        }
        var had = State.TextureSwap.Contains(name, StringComparer.OrdinalIgnoreCase);
        if (wanted == had && _texSwapKnown && _texSwapError == null)
            return _texSwapNext;
        if (wanted != had)
        {
            State.TextureSwap.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.TextureSwap.Add(name);
            SaveState();
        }
        return SyncTextureSwap();
    }

    // Brings overlay.ini [texswap] enabled in line with the requests; returns whether swaps will be on at the next start.
    public static bool SyncTextureSwap()
    {
        var wanted = State.TextureSwap.Any(n => Entries.TryGetValue(n, out var e) && e.Installed != null && e.Error == null
                                               && IsEnabled(e) && Accepts(e.Installed.ApiLevel));
        try
        {
            var next = OverlayIni.SyncTextureSwap(OverlayIniPath, wanted, out var changed);
            if (changed || !_texSwapKnown || next != _texSwapNext)
                Host.Log($"texture swaps {(next ? "on" : "off")} from the next game start{(next == wanted ? "" : " (set by hand in overlay.ini)")}");
            _texSwapNext = next;
            _texSwapKnown = true;
            _texSwapError = null;
            return next;
        }
        catch (Exception ex)
        {
            if (_texSwapError != ex.Message)
                Host.Log("texture swap setting not saved: " + ex.Message);
            _texSwapError = ex.Message;
            return _texSwapKnown && _texSwapNext;
        }
    }
}
