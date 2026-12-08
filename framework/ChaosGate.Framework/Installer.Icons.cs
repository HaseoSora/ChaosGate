using System.Numerics;

namespace ChaosGate;

// icon.png in a plugin folder, shown on its card. Only folders on disk have one; the tree hash covers it for official copies.
internal static partial class Installer
{
    private const int IconSide = 22, IconMaxSide = 256;
    private const long IconMaxBytes = 512 * 1024;

    private sealed class IconSlot
    {
        public string Stamp = "";
        public GameTexture? Texture;
        public long CheckedAt;
    }

    private static readonly Dictionary<string, IconSlot> Icons = new(StringComparer.OrdinalIgnoreCase);
    private static int _iconScan = -1;

    // After a rescan, folders no entry uses any more lose their icon and its texture.
    private static void PruneIcons()
    {
        if (_iconScan == PluginManager.ScanCount)
            return;
        _iconScan = PluginManager.ScanCount;
        var live = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var e in PluginManager.Entries.Values)
        {
            if (e.Installed?.Directory is { } a)
                live.Add(a);
            if (e.Available?.Directory is { } b)
                live.Add(b);
        }
        foreach (var dir in Icons.Keys.Where(d => !live.Contains(d) || !Directory.Exists(d)).ToList())
        {
            Icons[dir].Texture?.Dispose();
            Icons.Remove(dir);
        }
    }

    private static void CardIcon(PluginEntry e)
    {
        if (IconOf(e) is not { } tex)
            return;
        var p = Ui.CursorScreenPos;
        ChaosGate.Draw.Image(tex, p, p + new Vector2(IconSide, IconSide));
        Ui.Dummy(new Vector2(IconSide, IconSide));
        Ui.SameLine(0, 8);
    }

    private static GameTexture? IconOf(PluginEntry e)
    {
        PruneIcons();
        var dir = e.Installed?.Directory ?? e.Available?.Directory;
        if (string.IsNullOrEmpty(dir))
            return null;
        if (!Icons.TryGetValue(dir, out var slot))
            Icons[dir] = slot = new IconSlot();
        var now = Environment.TickCount64;
        if (slot.CheckedAt != 0 && now - slot.CheckedAt < 2000)
            return slot.Texture;
        slot.CheckedAt = now;
        var path = Path.Combine(dir, "icon.png");
        string stamp;
        try
        {
            var f = new FileInfo(path);
            stamp = f.Exists ? $"{f.Length}/{f.LastWriteTimeUtc.Ticks}" : "";
        }
        catch (Exception)
        {
            stamp = "";
        }
        if (stamp == slot.Stamp)
            return slot.Texture;
        slot.Stamp = stamp;
        slot.Texture?.Dispose();
        slot.Texture = stamp.Length == 0 ? null : LoadIcon(path);
        return slot.Texture;
    }

    private static GameTexture? LoadIcon(string path)
    {
        try
        {
            var bytes = File.ReadAllBytes(path);
            if (bytes.Length > IconMaxBytes)
            {
                Host.Log($"{path}: icon larger than {IconMaxBytes / 1024} KB, not shown");
                return null;
            }
            var (w, h, rgba) = Png.Decode(bytes, IconMaxSide);
            return GameTexture.Create(w, h, rgba);
        }
        catch (Exception ex)
        {
            Host.Log($"{path}: icon not shown: {ex.Message}");
            return null;
        }
    }
}
