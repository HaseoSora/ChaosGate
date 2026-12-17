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

    private const int MaxPromoteKeys = 16;
    private static int _overCapLogged;

    internal static bool IsRenderThread => _renderThread != 0 && Environment.CurrentManagedThreadId == _renderThread;

    private static bool OnRenderThread(string name)
    {
        if (_renderThread != 0 && Environment.CurrentManagedThreadId == _renderThread)
            return true;
        if (!_offThreadLogged)
            Host.Log($"{name}: texture swap request ignored: not on the render thread");
        _offThreadLogged = true;
        return false;
    }

    // The request is stored in plugins.json and counts only while the plugin is installed, enabled and not stopped.
    public static bool RequestTextureSwap(string name, bool wanted)
    {
        if (!OnRenderThread(name))
            return false;
        var had = State.TextureSwap.Contains(name, StringComparer.OrdinalIgnoreCase);
        var keys = !wanted && State.TextureKeys.Remove(name);
        if (wanted == had && !keys && _texSwapKnown && _texSwapError == null)
            return _texSwapNext;
        if (wanted != had || keys)
        {
            State.TextureSwap.RemoveAll(n => n.Equals(name, StringComparison.OrdinalIgnoreCase));
            if (wanted)
                State.TextureSwap.Add(name);
            SaveState();
        }
        return SyncTextureSwap();
    }

    public const string SwapRestartText = "Restart the game to show its textures.";

    // The upload hooks are chosen at game start, so a request made while they are off waits for the next start.
    public static bool SwapNeedsRestart(PluginEntry e) =>
        _texSwapNext && TextureSwap.State is TextureSwapState.Off or TextureSwapState.LogOnly
        && (State.TextureSwap.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase)
            || State.TextureKeys.TryGetValue(e.InternalName, out var keys) && keys.Count > 0);

    public static string PromoteText(TextureKey key, int scale) => $"{key} x{scale}";

    // Key requests count while the plugin is installed and not held, enabled or not, so a later enable or style change
    // needs no restart. An update keeps them; uninstalling drops them.
    public static bool RequestTextureKey(string name, TextureKey key, int scale)
    {
        if (key.Width <= 0 || key.Height <= 0 || key.Format != 0)
            throw new ArgumentOutOfRangeException(nameof(key), "the key needs a positive size and format 0");
        if (scale < 0 || scale > 8 || (long)key.Width * scale > 2048 || (long)key.Height * scale > 2048)
            throw new ArgumentOutOfRangeException(nameof(scale), "scale is 0 (withdraw) or 1 to 8, at most 2048 on each side");
        if (!OnRenderThread(name))
            return false;
        var prefix = key + " x";
        var list = State.TextureKeys.TryGetValue(name, out var l) ? l : new List<string>();
        var text = PromoteText(key, scale);
        var had = list.Any(t => t.Equals(text, StringComparison.OrdinalIgnoreCase));
        var changed = scale == 0 ? list.RemoveAll(t => t.StartsWith(prefix, StringComparison.OrdinalIgnoreCase)) > 0 : !had;
        if (!changed && _texSwapKnown && _texSwapError == null)
            return _texSwapNext;
        if (changed)
        {
            if (scale != 0)
            {
                list.RemoveAll(t => t.StartsWith(prefix, StringComparison.OrdinalIgnoreCase));
                list.Add(text);
            }
            if (list.Count == 0)
                State.TextureKeys.Remove(name);
            else
                State.TextureKeys[name] = list;
            SaveState();
        }
        return SyncTextureSwap();
    }

    // Held at scale 1 from every start, so a plugin installed mid-session can still change a texture the game uploads once.
    // 256x256 exact 07a96b822b7f00c6: menu window atlas xwindo00 of client 0.1.720a.
    private static readonly string[] DefaultKeys = { "256x256 exact 07a96b822b7f00c6 x1" };

    // overlay.ini promote= value: each key once with its largest scale, from installed plugins ChaosGate accepts, plus DefaultKeys.
    private static string? PromoteValue(bool withDefaults = true)
    {
        var best = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);
        var requests = State.TextureKeys.Select(kv => kv);
        if (withDefaults)
            requests = requests.Append(new KeyValuePair<string, List<string>>("", DefaultKeys.ToList()));
        foreach (var (name, list) in requests)
        {
            if (name.Length > 0 && (!Entries.TryGetValue(name, out var e) || e.Installed == null || !Accepts(e.Installed.ApiLevel) || HoldOf(e) != null))
                continue;
            foreach (var t in list)
            {
                var cut = t.LastIndexOf(" x", StringComparison.Ordinal);
                if (cut <= 0 || !int.TryParse(t[(cut + 2)..], out var k) || k < 1 || k > 8)
                    continue;
                string key;
                try { key = TextureKey.Parse(t[..cut]).ToString(); }
                catch (FormatException) { continue; }
                best[key] = Math.Max(best.GetValueOrDefault(key), k);
            }
        }
        if (best.Count == 0)
            return null;
        if (withDefaults && best.Count > MaxPromoteKeys && best.Count != _overCapLogged)
        {
            _overCapLogged = best.Count;
            Host.Log($"{best.Count} textures asked to be held from game start; only {MaxPromoteKeys} are held, the others change at their next upload or by a late search");
        }
        return string.Join(";", best.OrderBy(kv => kv.Key, StringComparer.OrdinalIgnoreCase).Take(MaxPromoteKeys).Select(kv => $"{kv.Key} x{kv.Value}"));
    }

    private static int _syncDeferred;

    // Inside a batch the sync waits for the batch's own call at its end.
    private static void SyncTextureSwapLater()
    {
        if (_syncDeferred == 0)
            SyncTextureSwap();
    }

    // Brings overlay.ini [texswap] enabled and promote in line with the requests; returns whether swaps will be on at the next start.
    public static bool SyncTextureSwap()
    {
        SyncUltrawide();
        var promote = PromoteValue();
        // Default keys alone are no request: they must not undo an enabled=0 set by hand.
        var wanted = PromoteValue(withDefaults: false) != null || State.TextureSwap.Any(n => Entries.TryGetValue(n, out var e) && e.Installed != null && e.Error == null
                                               && HoldOf(e) == null && IsEnabled(e) && Accepts(e.Installed.ApiLevel));
        try
        {
            var next = OverlayIni.SyncTextureSwap(OverlayIniPath, wanted, out var changed);
            OverlayIni.SyncPromote(OverlayIniPath, promote, out var promoteChanged);
            // The late search (finding textures uploaded before a swap was registered) runs only while such a plugin is installed.
            var late = PromoteValue(withDefaults: false) != null || State.TextureSwap.Any(n => Entries.TryGetValue(n, out var e) && e.Installed != null
                                                   && HoldOf(e) == null && Accepts(e.Installed.ApiLevel));
            if (OverlayIni.SyncLate(OverlayIniPath, late))
                Host.Log($"late texture search {(late ? "on" : "off")} from the next game start");
            if (promoteChanged)
                Host.Log(promote == null ? "no textures prepared for live changes from the next game start"
                                         : $"textures prepared for live changes from the next game start: {promote}");
            if (changed || !_texSwapKnown || next != _texSwapNext)
                Host.Log($"texture swaps {(next ? "on" : "off")} from the next game start{(next ? "" : " (enabled=0 in overlay.ini)")}");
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
