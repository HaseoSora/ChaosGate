using System.Collections.Concurrent;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace ChaosGate;

/// <summary>What became of a queued settings delete: deleted, left for the next start, not deleted, or dropped by Forget.</summary>
public enum SettingsOutcome { Deleted, InUse, Failed, Kept }

/// <summary>Deletes plugin settings folders on a worker. Folders still in use are retried at the next start.</summary>
internal static partial class SettingsCleanup
{
    private static readonly object Gate = new();
    private static Task _work = Task.CompletedTask;

    /// <summary>What became of each queued delete or forget, drained on the render thread.</summary>
    public static readonly ConcurrentQueue<(string Name, string Shown, SettingsOutcome Outcome)> Results = new();

    private static string Root => Path.GetFullPath(Path.Combine(Host.HomeDir, "pluginConfigs"));
    private static string PendingPath => Path.Combine(Host.HomeDir, "pluginConfigs-delete.json");

    [GeneratedRegex(@"\.del-[0-9a-f]{32}$")]
    private static partial Regex AsidePattern();

    internal static Task Work => _work;

    /// <summary>Render thread. Queues the delete of pluginConfigs/name; false when name is not a plugin name.</summary>
    public static bool Queue(string internalName, string shown)
    {
        if (!PluginSignature.ValidName(internalName) || !DirectChild(internalName))
            return false;
        _work = _work.ContinueWith(_ => Results.Enqueue((internalName, shown, Delete(internalName))), TaskScheduler.Default);
        return true;
    }

    /// <summary>Render thread. Drops a pending delete of name: its plugin was installed or loaded again, or kept its settings.</summary>
    public static void Forget(string internalName)
    {
        if (!PluginSignature.ValidName(internalName))
            return;
        _work = _work.ContinueWith(_ =>
        {
            try
            {
                lock (Gate)
                    Update(p => p.Remove(internalName));
            }
            catch (Exception ex)
            {
                Host.Log($"{internalName}: pending settings delete not dropped: {ex.Message}");
            }
            Results.Enqueue((internalName, "", SettingsOutcome.Kept));
        }, TaskScheduler.Default);
    }

    /// <summary>Render thread. Renames pluginConfigs/name to name.third-party, or the first free name.third-party-N,
    /// on a worker; done gets why nothing was moved, or null and the new path (null when there was no folder).</summary>
    public static void MoveAside(string internalName, Action<string?, string?> done)
    {
        if (!PluginSignature.ValidName(internalName) || !DirectChild(internalName))
        {
            done("its settings folder name cannot be used", null);
            return;
        }
        _work = _work.ContinueWith(_ =>
        {
            var error = AsideNow(internalName, out var moved);
            done(error, moved);
        }, TaskScheduler.Default);
    }

    /// <summary>Worker. MoveAside without the queue; waits for a running cleanup step.</summary>
    public static string? AsideNow(string internalName, out string? moved, Func<bool>? skip = null)
    {
        moved = null;
        if (!PluginSignature.ValidName(internalName) || !DirectChild(internalName))
            return "its settings folder name cannot be used";
        string? error;
        try
        {
            lock (Gate)
            {
                // Checked under the lock so a cancel's MoveBack cannot run between the check and the move.
                if (skip?.Invoke() == true)
                    return "the install was cancelled";
                error = Aside(internalName, out moved);
            }
        }
        catch (Exception ex)
        {
            error = ex.Message;
        }
        if (error != null)
            Host.Log($"{internalName}: settings folder not moved aside: {error}");
        return error;
    }

    /// <summary>Render thread. Renames a folder MoveAside moved back to pluginConfigs/name on a worker, if that name is still free.</summary>
    public static void MoveBack(string internalName, string moved)
    {
        if (!PluginSignature.ValidName(internalName) || !DirectChild(internalName)
            || !string.Equals(Path.GetDirectoryName(Path.GetFullPath(moved)), Root, StringComparison.OrdinalIgnoreCase))
            return;
        _work = _work.ContinueWith(_ =>
        {
            try
            {
                lock (Gate)
                {
                    var dir = Path.Combine(Root, internalName);
                    if (!Present(moved))
                        return;
                    if (Present(dir))
                    {
                        Host.Log($"{internalName}: settings left in {Path.GetFileName(moved)}, a new settings folder exists");
                        return;
                    }
                    if ((File.GetAttributes(moved) & FileAttributes.Directory) == 0)
                        File.Move(moved, dir);
                    else
                        Directory.Move(moved, dir);
                    Host.Log($"{internalName}: settings folder moved back from {Path.GetFileName(moved)}");
                }
            }
            catch (Exception ex)
            {
                Host.Log($"{internalName}: settings left in {Path.GetFileName(moved)}: {ex.Message}");
            }
        }, TaskScheduler.Default);
    }

    private static string? Aside(string name, out string? moved)
    {
        moved = null;
        var dir = Path.Combine(Root, name);
        if (!Present(dir))
            return null;
        for (var n = 1; n <= 99; n++)
        {
            var aside = Path.Combine(Root, n == 1 ? $"{name}.third-party" : $"{name}.third-party-{n}");
            if (Present(aside))
                continue;
            try
            {
                if ((File.GetAttributes(dir) & FileAttributes.Directory) == 0)
                    File.Move(dir, aside);
                else
                    Directory.Move(dir, aside);
                Host.Log($"{name}: settings folder moved to {Path.GetFileName(aside)}");
                moved = aside;
                return null;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                return Present(dir) && !Present(aside) ? "its settings folder is in use" : ex.Message;
            }
        }
        return "no free name for its settings folder";
    }

    /// <summary>Start worker, before any plugin loads. Folders of plugins installed again are kept.</summary>
    public static void RunPending(Func<string, bool> installed)
    {
        try
        {
            lock (Gate)
            {
                if (Load() is not { Count: > 0 } pending)
                    return;
                foreach (var folder in pending)
                {
                    if (installed(folder))
                        Update(p => p.Remove(folder));
                    else if (AsidePattern().IsMatch(folder))
                    {
                        if (TryDeleteTree(folder))
                            Update(p => p.Remove(folder));
                    }
                    else
                        MoveAndDelete(folder);
                }
            }
        }
        catch (Exception ex)
        {
            Host.Log("pending settings deletes failed: " + ex.Message);
        }
    }

    private static SettingsOutcome Delete(string name)
    {
        try
        {
            lock (Gate)
                return MoveAndDelete(name);
        }
        catch (Exception ex)
        {
            Host.Log($"{name}: settings folder not deleted: {ex.Message}");
            return SettingsOutcome.Failed;
        }
    }

    // An open file blocks the rename; a loaded DLL does not, it only fails the delete, so the aside is retried at the next start.
    private static SettingsOutcome MoveAndDelete(string name)
    {
        var dir = Path.Combine(Root, name);
        if (!Present(dir))
        {
            Update(p => p.Remove(name));
            return SettingsOutcome.Deleted;
        }
        var aside = $"{name}.del-{Guid.NewGuid():N}";
        if (!Update(p => p.Add(name) | p.Add(aside)))
        {
            Host.Log($"{name}: settings folder not deleted, the pending list could not be saved");
            return SettingsOutcome.Failed;
        }
        try
        {
            if ((File.GetAttributes(dir) & FileAttributes.Directory) == 0)
                File.Move(dir, Path.Combine(Root, aside));
            else
                Directory.Move(dir, Path.Combine(Root, aside));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Update(p => p.Remove(aside));
            Host.Log($"{name}: settings folder is in use, deleted at the next start ({ex.Message})");
            return SettingsOutcome.InUse;
        }
        Update(p => p.Remove(name));
        if (TryDeleteTree(aside))
            Update(p => p.Remove(aside));
        return SettingsOutcome.Deleted;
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

    // A junction or link is removed as itself; its target is never entered. Other reparse points, such as OneDrive folders, are emptied.
    private static void DeleteTree(DirectoryInfo d)
    {
        if (d.LinkTarget == null)
        {
            foreach (var i in d.GetFileSystemInfos())
            {
                if (i is DirectoryInfo sub)
                {
                    DeleteTree(sub);
                    continue;
                }
                if ((i.Attributes & FileAttributes.ReadOnly) != 0 && i.LinkTarget == null)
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

    // Plugin names and their asides only, so a crafted record cannot name an 8.3 alias such as TEXTUR~1.
    private static bool Recorded(string n)
    {
        var m = AsidePattern().Match(n);
        return PluginSignature.ValidName(m.Success ? n[..m.Index] : n) && DirectChild(n);
    }

    // Read fresh each time so another client on the same HomeDir keeps its entries; null when it cannot be read.
    private static HashSet<string>? Load()
    {
        var pending = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            if (File.Exists(PendingPath))
                foreach (var n in JsonSerializer.Deserialize<string[]>(File.ReadAllText(PendingPath)) ?? Array.Empty<string>())
                    if (n != null && Recorded(n))
                        pending.Add(n);
            return pending;
        }
        catch (JsonException ex)
        {
            Host.Log("pending settings deletes not read: " + ex.Message);
            return pending;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log("pending settings deletes not read: " + ex.Message);
            return null;
        }
    }

    // Caller holds Gate; the mutex serialises the read and write with other processes on the same HomeDir.
    private static bool Update(Func<HashSet<string>, bool> change)
    {
        var id = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(Path.GetFullPath(Host.HomeDir).ToUpperInvariant())))[..32];
        using var other = new Mutex(false, @"Local\ChaosGate.SettingsCleanup." + id);
        try
        {
            if (!other.WaitOne(5000))
            {
                Host.Log("pending settings deletes not saved: another client holds the list");
                return false;
            }
        }
        catch (AbandonedMutexException)
        {
        }
        try
        {
            return Load() is { } pending && (!change(pending) || Save(pending));
        }
        finally
        {
            other.ReleaseMutex();
        }
    }

    private static bool Save(HashSet<string> pending)
    {
        try
        {
            if (pending.Count == 0)
            {
                File.Delete(PendingPath);
                return true;
            }
            var tmp = PendingPath + ".tmp";
            File.WriteAllText(tmp, JsonSerializer.Serialize(pending.Order(StringComparer.OrdinalIgnoreCase).ToArray()));
            File.Move(tmp, PendingPath, true);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log("pending settings deletes not saved: " + ex.Message);
            return false;
        }
    }
}
