using System.Collections.Concurrent;

namespace ChaosGate;

// Hashing and copying run on workers; only the render thread loads plugins, moves folders or changes entries.
internal static partial class PluginManager
{
    private sealed record FolderHash(string Dir, string Stamp, string Hash, string? TreeStamp, string? Tree);

    private sealed class CopyJob
    {
        public required string Name, Shown, Version, Source, Staging, Target;
        public required PluginEntry Entry;
        public string? ExpectTree, Cleanup;
        // Saved only once the files are in, so a failed copy keeps the previous record.
        public SignedPlugin? Origin;
        public ThirdPartyOffer? Third;
        public ThirdPartyOrigin? ThirdOrigin;
        public Action<PluginEntry, bool>? Done;
        // Settings a replaced plugin left in pluginConfigs/Name since the replace began are moved aside again.
        public bool SettingsAside;
        public volatile bool Cancelled;

        // Render thread only.
        public bool ReleaseInFlight, TrackSource, MissedScan;

        // Written by the worker before it queues the job.
        public string SourceHash = "", Stamp = "", Hash = "", TreeStamp = "", Tree = "";
        public string? Error;
        public bool TreeMismatch;
    }

    private static readonly Dictionary<string, CopyJob> Copies = new(StringComparer.OrdinalIgnoreCase);
    private static readonly ConcurrentQueue<CopyJob> Copied = new();
    private static readonly Dictionary<string, (string Stamp, string Hash)> HashCache = new(StringComparer.OrdinalIgnoreCase);
    private static Task<List<FolderHash>>? _scan;

    public static bool IsInstalling(string name) => Copies.ContainsKey(name);

    private static string NewTag() => Guid.NewGuid().ToString("N")[..8];

    // Starts a scan round once the watched folders settled, or applies the one that finished.
    private static void TickFiles()
    {
        while (Copied.TryDequeue(out var j))
        {
            try { FinishCopy(j); }
            catch (Exception ex) { Host.Log($"{j.Name}: install finish failed: {ex}"); }
        }
        if (Preparing.Count > 0)
            FinishPrepared();
        if (_scan != null)
        {
            if (!_scan.IsCompleted)
                return;
            var done = _scan;
            _scan = null;
            ApplyScan(done.IsCompletedSuccessfully ? done.Result : new List<FolderHash>());
            return;
        }
        var since = Interlocked.Read(ref _dirtySince);
        if (since == 0 || Environment.TickCount64 - since < 1000)
            return;
        Interlocked.CompareExchange(ref _dirtySince, 0, since);
        var roots = State.LocalSource ? new[] { InstalledRoot, AvailableRoot } : new[] { InstalledRoot };
        var signed = SignedKeys();
        _scan = Task.Run(() => HashFolders(roots, signed));
    }

    private static string SignedKey(string name, string version) => name + "\n" + version;

    // Versions a signed entry names, so the worker tree-hashes only folders SignedMatch may compare.
    private static HashSet<string> SignedKeys()
    {
        var keys = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var p in RemoteList.Values.Concat(TestingList.Values))
            if (p.Verified)
                keys.Add(SignedKey(p.Entry.InternalName, p.Entry.Version));
        foreach (var o in Origins.Values)
            keys.Add(SignedKey(o.InternalName, o.Version));
        foreach (var o in ThirdOrigins.Values)
            keys.Add(SignedKey(o.InternalName, o.Version));
        return keys;
    }

    // Worker. Each stamp is read before its hash, so a file written meanwhile makes the stamp stale, not the hash.
    private static List<FolderHash> HashFolders(string[] roots, HashSet<string> signed)
    {
        var list = new List<FolderHash>();
        foreach (var root in roots)
        {
            string[] dirs;
            try
            {
                if (!Directory.Exists(root))
                    continue;
                dirs = Directory.GetDirectories(root);
            }
            catch (Exception)
            {
                continue;
            }
            foreach (var dir in dirs)
            {
                if (dir.EndsWith(".new", StringComparison.OrdinalIgnoreCase) || dir.EndsWith(".old", StringComparison.OrdinalIgnoreCase))
                    continue;
                try
                {
                    var stamp = PluginFiles.Stamp(dir, tree: false);
                    var hash = PluginFiles.Hash(dir);
                    string? treeStamp = null, tree = null;
                    if (PluginManifest.Read(dir) is { } m && signed.Contains(SignedKey(m.InternalName, m.Version)))
                    {
                        treeStamp = PluginFiles.Stamp(dir, tree: true);
                        tree = PluginSignature.TreeHash(dir);
                    }
                    list.Add(new FolderHash(dir, stamp, hash, treeStamp, tree));
                }
                catch (Exception)
                {
                }
            }
        }
        return list;
    }

    private static void ApplyScan(List<FolderHash> folders)
    {
        HashCache.Clear();
        TreeCache.Clear();
        foreach (var f in folders)
        {
            HashCache[f.Dir] = (f.Stamp, f.Hash);
            if (f.Tree != null)
                TreeCache[f.Dir] = (f.TreeStamp!, f.Tree);
        }
        Rescan();
        foreach (var e in Entries.Values.ToList())
        {
            if (Copies.TryGetValue(e.InternalName, out var busy))
            {
                busy.MissedScan = true;
                continue;
            }
            // A failed update (for example one copied while its files were still being written) is retried
            // only once the plugin source changes again.
            if (State.AutoUpdate && e.Available != null && !e.OfferIsDownload && !e.NameConflict && (e.UpdateAvailable || (e.RetryUpdate && Accepts(e.Available.ApiLevel)))
                && Hash(e.Available) != e.TriedAvailableHash)
            {
                AutoUpdate(e);
            }
            else if (e.Loaded && State.HotReload && e.Installed != null && Hash(e.Installed) is var h && h != e.LoadedHash)
            {
                Host.Log($"reloading {e.InternalName}: files changed");
                StartPrepare(e, h);
            }
            else if (!e.Loaded && e.Error != null && e.Installed != null && State.HotReload && IsEnabled(e) && Hash(e.Installed) is var h2 && h2 != e.LoadedHash)
            {
                Host.Log($"retrying {e.InternalName}: its files changed");
                StartPrepare(e, h2);
            }
        }
    }

    private static readonly List<(PluginEntry Entry, Task<PreparedLoad> Task)> Preparing = new();

    // Hot reload and retry read the new assembly on a worker; a loaded old copy keeps running until it is ready.
    private static void StartPrepare(PluginEntry e, string hash)
    {
        var m = e.Installed!;
        if (!Accepts(m.ApiLevel) || HoldOf(e) != null)
        {
            if (e.Loaded)
                Unload(e);
            Load(e);
            return;
        }
        Preparing.Add((e, Task.Run(() => Prepare(m, hash))));
    }

    // A result whose manifest was replaced by a later scan is dropped; that scan started its own round.
    private static void FinishPrepared()
    {
        for (var i = 0; i < Preparing.Count; i++)
        {
            var (e, task) = Preparing[i];
            if (!task.IsCompleted)
                continue;
            Preparing.RemoveAt(i--);
            var p = task.Result;
            if (!ReferenceEquals(e.Installed, p.Manifest) || !State.HotReload || !Entries.TryGetValue(e.InternalName, out var cur) || cur != e
                || Copies.ContainsKey(e.InternalName) || (!e.Loaded && !IsEnabled(e)))
            {
                p.Discard();
                continue;
            }
            Unload(e);
            DiscardPrepared(e);
            e.Prepared = p;
            Load(e);
        }
    }

    // Top-level file hash, reused while the folder's stamp matches the one read with it.
    private static string Hash(PluginManifest m)
    {
        var dir = m.Directory;
        string stamp;
        try
        {
            stamp = PluginFiles.Stamp(dir, tree: false);
        }
        catch (Exception)
        {
            return "";
        }
        if (HashCache.TryGetValue(dir, out var c) && c.Stamp == stamp)
            return c.Hash;
        var hash = PluginFiles.Hash(dir);
        HashCache[dir] = (stamp, hash);
        return hash;
    }

    // Render thread. True when the copy started; done then runs on the render thread with the entry and whether the files went in.
    private static bool StartCopy(PluginEntry e, PluginManifest source, Action<PluginEntry, bool>? done, string? expectTree = null,
        string? cleanup = null, bool releaseInFlight = false, bool trackSource = false, SignedPlugin? origin = null, ThirdPartyOffer? third = null, ThirdPartyOrigin? thirdOrigin = null,
        bool settingsAside = false)
    {
        if (!PluginSignature.ValidName(source.InternalName))
        {
            e.InstallError = "Not installed: the plugin's InternalName cannot be used as a folder name.";
            Host.Log($"{source.InternalName}: not installed, invalid InternalName");
            return false;
        }
        if (Copies.ContainsKey(source.InternalName))
        {
            Host.Log($"{source.InternalName} {source.Version}: not installed, another install of it is still copying");
            return false;
        }
        var target = Path.Combine(InstalledRoot, source.InternalName);
        var job = new CopyJob
        {
            Name = source.InternalName,
            Shown = source.Name,
            Version = source.Version,
            Entry = e,
            Source = source.Directory,
            Target = target,
            // Unique, so a cancelled copy still running never shares a folder with a newer one.
            Staging = $"{target}.{NewTag()}.new",
            ExpectTree = expectTree,
            Origin = origin,
            Third = third,
            ThirdOrigin = thirdOrigin,
            Cleanup = cleanup,
            Done = done,
            ReleaseInFlight = releaseInFlight,
            TrackSource = trackSource,
            SettingsAside = settingsAside,
        };
        Copies[job.Name] = job;
        e.InstallError = null;
        Task.Run(() => RunCopy(job));
        return true;
    }

    // Worker.
    private static void RunCopy(CopyJob j)
    {
        try
        {
            j.SourceHash = PluginFiles.Hash(j.Source);
            PluginFiles.CopyDirectory(j.Source, j.Staging);
            j.Stamp = PluginFiles.Stamp(j.Staging, tree: false);
            j.Hash = PluginFiles.Hash(j.Staging);
            j.TreeStamp = PluginFiles.Stamp(j.Staging, tree: true);
            j.Tree = PluginSignature.TreeHash(j.Staging);
            if (j.ExpectTree != null && j.Tree != j.ExpectTree)
                j.TreeMismatch = true;
            else if (j.Hash != j.SourceHash)
                j.Error = "the plugin files changed while they were copied";
            else if (j.SettingsAside && SettingsCleanup.AsideNow(j.Name, out _, () => j.Cancelled) is { } why)
                j.Error = why;
        }
        catch (Exception ex)
        {
            j.Error = ex.Message;
        }
        Copied.Enqueue(j);
    }

    private static bool StagingIntact(CopyJob j)
    {
        try
        {
            return PluginFiles.Stamp(j.Staging, tree: true) == j.TreeStamp;
        }
        catch (Exception)
        {
            return false;
        }
    }

    // True while a cancelled copy's done runs, so callers can skip failure toasts for a cancel.
    private static bool CopyCancelled;

    // Done still runs, with a failure, so whatever waits on the copy ends.
    private static void CancelCopy(string name)
    {
        if (!Copies.Remove(name, out var j))
            return;
        j.Cancelled = true;
        if (j.ReleaseInFlight)
            InFlight.Remove(name);
        j.ReleaseInFlight = false;
        Host.Log($"{name} {j.Version}: install cancelled while its files were copied");
        var done = j.Done;
        j.Done = null;
        if (done == null)
            return;
        CopyCancelled = true;
        try
        {
            done(j.Entry, false);
        }
        catch (Exception ex)
        {
            Host.Log($"{name}: cancelled install follow-up failed: {ex}");
        }
        finally
        {
            CopyCancelled = false;
        }
    }

    private static void FinishCopy(CopyJob j)
    {
        if (j.ReleaseInFlight)
            InFlight.Remove(j.Name);
        if (j.MissedScan)
            Interlocked.Exchange(ref _dirtySince, Environment.TickCount64);
        string? oldDir = null;
        var ok = false;
        try
        {
            if (!Copies.TryGetValue(j.Name, out var current) || !ReferenceEquals(current, j))
                return;
            Copies.Remove(j.Name);
            var e = j.Entry;
            if (j.TrackSource)
                e.TriedAvailableHash = j.SourceHash;
            if (!j.TreeMismatch && j.Error == null && !StagingIntact(j))
            {
                if (j.ExpectTree != null)
                    j.TreeMismatch = true;
                else
                    j.Error = "the copied files changed before install";
            }
            if (!j.TreeMismatch && j.Error == null && j.Third != null && ThirdPartyInstallRefusal(e, j.Third, j.Shown) is { } refused)
            {
                Host.Log($"{j.Name} {j.Version}: not installed from {j.Third.RepoUrl}: {refused}");
                e.InstallError = "Not installed: " + refused + ".";
                Notifications.Add("Plugin not installed", $"{e.Display.Name} {j.Version}: {refused}", NotifyKind.Error);
                if (e.Installed != null && !e.Loaded && IsEnabled(e))
                    Load(e);
                j.Done?.Invoke(e, false);
                return;
            }
            if (j.TreeMismatch || j.Error != null)
            {
                if (j.TreeMismatch)
                {
                    const string problem = "unpacked files changed before install";
                    Host.Log($"{j.Name} {j.Version}: not installed: {problem}");
                    e.InstallError = "Not installed: " + problem;
                    Notifications.Add("Plugin not installed", $"{e.Display.Name} {j.Version}: {problem}", NotifyKind.Error);
                }
                else
                {
                    e.InstallError = "Install failed: " + j.Error;
                    Host.Log($"{j.Name}: {e.InstallError}");
                }
                // The copy never touched the installed folder; a switched-on plugin keeps or gets its current version.
                if (e.Installed != null && !e.Loaded && IsEnabled(e))
                    Load(e);
                j.Done?.Invoke(e, false);
                return;
            }
            var wasLoaded = e.Loaded;
            Unload(e);
            // The new version asks again in Initialize if it still swaps textures. Key requests stay, so the overlay
            // keeps preparing the texture across the update's restart.
            if (State.TextureSwap.RemoveAll(n => n.Equals(j.Name, StringComparison.OrdinalIgnoreCase)) > 0)
                SaveState();
            var old = $"{j.Target}.{NewTag()}.old";
            try
            {
                var hadTarget = Directory.Exists(j.Target);
                if (hadTarget)
                {
                    // Stale while the plugin folder exists; removed so a later restore finds a single old copy.
                    foreach (var stale in PluginFiles.TaggedOld(InstalledRoot, j.Name))
                        if (PluginFiles.Delete(stale) is { } why)
                            Host.Log($"{j.Name}: folder left in {stale}: {why}");
                    Directory.Move(j.Target, old);
                }
                try
                {
                    Directory.Move(j.Staging, j.Target);
                }
                catch
                {
                    if (hadTarget && !Directory.Exists(j.Target))
                    {
                        try { Directory.Move(old, j.Target); }
                        catch (Exception rex) { Host.Log($"{j.Name}: previous version left in {old}, restored at the next start: {rex.Message}"); }
                    }
                    throw;
                }
                if (hadTarget)
                    oldDir = old;
                e.Error = null;
                e.InstallError = null;
                ok = true;
            }
            catch (Exception ex)
            {
                e.InstallError = "Install failed: " + ex.Message;
                Host.Log($"{j.Name}: {e.InstallError}");
            }
            HashCache.Remove(j.Target);
            TreeCache.Remove(j.Target);
            if (ok)
            {
                SettingsCleanup.Forget(j.Name);
                if (j.Origin != null)
                    SaveOrigin(j.Origin);
                // Files from anywhere but a third-party repository end the link to it.
                if (j.ThirdOrigin != null)
                    SaveThirdOrigin(j.ThirdOrigin);
                else
                    ForgetThirdOrigin(j.Name);
                // A rename keeps names, sizes and times, so the staging folder's stamps hold for the target.
                HashCache[j.Target] = (j.Stamp, j.Hash);
                TreeCache[j.Target] = (j.TreeStamp, j.Tree);
            }
            Rescan();
            var cur = Entries.TryGetValue(j.Name, out var now) ? now : e;
            if (j.TrackSource)
                cur.TriedAvailableHash = j.SourceHash;
            if (cur.Installed != null && (wasLoaded || IsEnabled(cur)))
                Load(cur);
            j.Done?.Invoke(cur, ok);
        }
        finally
        {
            Discard(j.Name, ok ? null : j.Staging, oldDir, j.Cleanup);
        }
    }

    // Deletes leftover folders on a worker; each has a unique name, so nothing else writes there.
    private static void Discard(string name, params string?[] dirs)
    {
        var list = dirs.Where(d => d != null).Cast<string>().ToArray();
        if (list.Length == 0)
            return;
        Task.Run(() =>
        {
            foreach (var d in list)
                if (PluginFiles.Delete(d) is { } why)
                    Host.Log($"{name}: folder left in {d}: {why}");
        });
    }

    private static void CleanStaging()
    {
        try
        {
            foreach (var line in PluginFiles.CleanStaging(InstalledRoot))
                Host.Log(line);
        }
        catch (Exception ex)
        {
            Host.Log("plugin staging folders not checked: " + ex.Message);
        }
    }
}
