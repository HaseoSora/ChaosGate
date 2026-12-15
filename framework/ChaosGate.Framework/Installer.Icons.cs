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
        // A later check runs on a worker; the current texture stays until it finishes.
        public Task<IconCheck?>? Pending;
    }

    private sealed record IconCheck(string Stamp, int Width, int Height, byte[]? Rgba);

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
        var side = IconSide * Z;
        ChaosGate.Draw.Image(tex, p, p + new Vector2(side, side));
        Ui.Dummy(new Vector2(side, side));
        Ui.SameLine(0, 8 * Z);
    }

    private static GameTexture? IconOf(PluginEntry e)
    {
        PruneIcons();
        var dir = e.Installed?.Directory ?? e.Available?.Directory;
        if (string.IsNullOrEmpty(dir))
            return null;
        if (!Icons.TryGetValue(dir, out var slot))
            Icons[dir] = slot = new IconSlot();
        if (slot.Pending is { } pending)
        {
            if (!pending.IsCompleted)
                return slot.Texture;
            slot.Pending = null;
            if (pending.IsCompletedSuccessfully && pending.Result is { } r && r.Stamp != slot.Stamp)
            {
                slot.Stamp = r.Stamp;
                slot.Texture?.Dispose();
                slot.Texture = r.Rgba == null ? null : CreateIcon(path: Path.Combine(dir, "icon.png"), r);
            }
            return slot.Texture;
        }
        var now = Environment.TickCount64;
        if (slot.CheckedAt != 0 && now - slot.CheckedAt < 2000)
            return slot.Texture;
        var first = slot.CheckedAt == 0;
        slot.CheckedAt = now;
        var path = Path.Combine(dir, "icon.png");
        if (!first)
        {
            var known = slot.Stamp;
            slot.Pending = Task.Run(() => CheckIcon(path, known));
            return slot.Texture;
        }
        var stamp = IconStamp(path);
        if (stamp == slot.Stamp)
            return slot.Texture;
        slot.Stamp = stamp;
        slot.Texture?.Dispose();
        slot.Texture = stamp.Length == 0 ? null : LoadIcon(path);
        return slot.Texture;
    }

    private static string IconStamp(string path)
    {
        try
        {
            var f = new FileInfo(path);
            return f.Exists ? $"{f.Length}/{f.LastWriteTimeUtc.Ticks}" : "";
        }
        catch (Exception)
        {
            return "";
        }
    }

    // Worker. Null when the stamp is unchanged.
    private static IconCheck? CheckIcon(string path, string known)
    {
        var stamp = IconStamp(path);
        if (stamp == known)
            return null;
        return stamp.Length == 0 || DecodeIcon(path) is not { } img ? new IconCheck(stamp, 0, 0, null) : new IconCheck(stamp, img.W, img.H, img.Rgba);
    }

    private static (int W, int H, byte[] Rgba)? DecodeIcon(string path)
    {
        try
        {
            var bytes = File.ReadAllBytes(path);
            if (bytes.Length > IconMaxBytes)
            {
                Host.Log($"{path}: icon larger than {IconMaxBytes / 1024} KB, not shown");
                return null;
            }
            return Png.Decode(bytes, IconMaxSide);
        }
        catch (Exception ex)
        {
            Host.Log($"{path}: icon not shown: {ex.Message}");
            return null;
        }
    }

    private static GameTexture? CreateIcon(string path, IconCheck r)
    {
        try
        {
            return GameTexture.Create(r.Width, r.Height, r.Rgba!);
        }
        catch (Exception ex)
        {
            Host.Log($"{path}: icon not shown: {ex.Message}");
            return null;
        }
    }

    private static GameTexture? LoadIcon(string path)
    {
        if (DecodeIcon(path) is not { } img)
            return null;
        return CreateIcon(path, new IconCheck("", img.W, img.H, img.Rgba));
    }
}
