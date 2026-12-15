using System.Collections.Concurrent;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace ChaosGate;

/// <summary>Deletes plugin settings folders on a worker. Folders still in use are retried at the next start.</summary>
internal static partial class SettingsCleanup
{
    private static readonly object Gate = new();
    private static HashSet<string>? _pending;
    private static Task _work = Task.CompletedTask;

    /// <summary>Names whose folder could not be deleted this session; drained on the render thread.</summary>
    public static readonly ConcurrentQueue<string> Deferred = new();

    private static string Root => Path.GetFullPath(Path.Combine(Host.HomeDir, "pluginConfigs"));
    private static string PendingPath => Path.Combine(Host.HomeDir, "pluginConfigs-delete.json");

    [GeneratedRegex(@"\.del-[0-9a-f]{32}$")]
    private static partial Regex AsidePattern();

    internal static Task Work => _work;

    /// <summary>Render thread. Queues the delete of pluginConfigs/name; false when name is not a direct child of it.</summary>
    public static bool Queue(string internalName)
    {
        if (!DirectChild(internalName))
            return false;
        _work = _work.ContinueWith(_ => Delete(internalName), TaskScheduler.Default);
        return true;
    }

    /// <summary>Start worker, before any plugin loads. Folders of plugins installed again are kept.</summary>
    public static void RunPending(Func<string, bool> installed)
    {
        try
        {
            lock (Gate)
            {
                var pending = Load();
                if (pending.Count == 0)
                    return;
                foreach (var folder in pending.ToArray())
                {
                    if (installed(folder))
                        pending.Remove(folder);
                    else if (AsidePattern().IsMatch(folder))
                    {
                        if (TryDeleteTree(folder))
                            pending.Remove(folder);
                    }
                    else
                        MoveAndDelete(folder, pending);
                }
                Save(pending);
            }
        }
        catch (Exception ex)
        {
            Host.Log("pending settings deletes failed: " + ex.Message);
        }
    }

    private static void Delete(string name)
    {
        try
        {
            lock (Gate)
            {
                var pending = Load();
                if (!MoveAndDelete(name, pending))
                    Deferred.Enqueue(name);
                Save(pending);
            }
        }
        catch (Exception ex)
        {
            Host.Log($"{name}: settings folder not deleted: {ex.Message}");
        }
    }

    // Renaming first makes an in-use folder fail before anything inside it is deleted.
    private static bool MoveAndDelete(string name, HashSet<string> pending)
    {
        var dir = Path.Combine(Root, name);
        if (!Present(dir))
        {
            pending.Remove(name);
            return true;
        }
        var aside = $"{name}.del-{Guid.NewGuid():N}";
        pending.Add(name);
        pending.Add(aside);
        Save(pending);
        try
        {
            if ((File.GetAttributes(dir) & FileAttributes.Directory) == 0)
                File.Move(dir, Path.Combine(Root, aside));
            else
                Directory.Move(dir, Path.Combine(Root, aside));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            pending.Remove(aside);
            Host.Log($"{name}: settings folder is in use, deleted at the next start ({ex.Message})");
            return false;
        }
        pending.Remove(name);
        if (TryDeleteTree(aside))
            pending.Remove(aside);
        return true;
    }

    private static bool TryDeleteTree(string folder)
    {
        var path = Path.Combine(Root, folder);
        try
        {
            if (!Present(path))
                return true;
            if ((File.GetAttributes(path) & FileAttributes.Directory) == 0)
                File.Delete(path);
            else
                DeleteTree(new DirectoryInfo(path));
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log($"{folder}: not fully deleted, retried at the next start ({ex.Message})");
            return false;
        }
    }

    // A junction or link is removed as itself; its target is never entered.
    private static void DeleteTree(DirectoryInfo d)
    {
        if ((d.Attributes & FileAttributes.ReparsePoint) == 0)
        {
            foreach (var i in d.GetFileSystemInfos())
            {
                if (i is DirectoryInfo sub)
                {
                    DeleteTree(sub);
                    continue;
                }
                if ((i.Attributes & (FileAttributes.ReadOnly | FileAttributes.ReparsePoint)) == FileAttributes.ReadOnly)
                    i.Attributes &= ~FileAttributes.ReadOnly;
                i.Delete();
            }
            if ((d.Attributes & FileAttributes.ReadOnly) != 0)
                d.Attributes &= ~FileAttributes.ReadOnly;
        }
        d.Delete();
    }

    private static bool Present(string path)
    {
        try
        {
            File.GetAttributes(path);
            return true;
        }
        catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
        {
            return false;
        }
    }

    private static bool DirectChild(string name)
    {
        try
        {
            var full = Path.GetFullPath(Path.Combine(Root, name));
            return name.Length > 0 && Path.GetFileName(full) == name && string.Equals(Path.GetDirectoryName(full), Root, StringComparison.OrdinalIgnoreCase);
        }
        catch (Exception ex) when (ex is ArgumentException or NotSupportedException or PathTooLongException)
        {
            return false;
        }
    }

    private static HashSet<string> Load()
    {
        if (_pending != null)
            return _pending;
        _pending = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            if (File.Exists(PendingPath))
                foreach (var n in JsonSerializer.Deserialize<string[]>(File.ReadAllText(PendingPath)) ?? Array.Empty<string>())
                    if (n != null && DirectChild(n))
                        _pending.Add(n);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            Host.Log("pending settings deletes not read: " + ex.Message);
        }
        return _pending;
    }

    private static void Save(HashSet<string> pending)
    {
        try
        {
            if (pending.Count == 0)
            {
                File.Delete(PendingPath);
                return;
            }
            var tmp = PendingPath + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(pending.Order(StringComparer.OrdinalIgnoreCase).ToArray()));
            File.Move(tmp, PendingPath, true);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log("pending settings deletes not saved: " + ex.Message);
        }
    }
}
