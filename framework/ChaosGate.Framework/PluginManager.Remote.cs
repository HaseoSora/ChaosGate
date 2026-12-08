using System.Collections.Concurrent;
using System.Text.Json;

namespace ChaosGate;

internal sealed class RemotePlugin
{
    public RemotePlugin(SignedPlugin entry, string? problem)
    {
        Entry = entry;
        Problem = problem;
        Manifest = new PluginManifest
        {
            InternalName = entry.InternalName,
            Name = entry.Name.Length > 0 ? entry.Name : entry.InternalName,
            Author = entry.Author,
            Version = entry.Version,
            Description = entry.Description,
            Tags = entry.Tags,
            ApiLevel = entry.ApiLevel,
            Changelog = entry.Changelog,
        };
    }

    public SignedPlugin Entry { get; }
    public PluginManifest Manifest { get; }

    // Null when the signature checks out; otherwise the plugin is shown but never installed.
    public string? Problem { get; }
    public bool Verified => Problem == null;
    public string Key => Entry.InternalName + " " + Entry.Version + " " + Entry.Sha256;
}

// Official plugins from a signed list on GitHub. Network and unpacking run on worker tasks; everything that
// touches entries or installs runs on the render thread in TickRemote.
internal static partial class PluginManager
{
    public const string DefaultRemoteUrl = "https://" + PluginSignature.ReleaseHome + "download/plugins/pluginmaster.json";
    private static readonly TimeSpan RepoTimeout = TimeSpan.FromSeconds(15), ZipTimeout = TimeSpan.FromSeconds(90);
    private const int MaxRemotePlugins = 500;

    private sealed record FetchResult(List<RemotePlugin>? Plugins, string? Error);
    private sealed record DownloadResult(SignedPlugin Entry, bool Enable, string? Dir, string? Problem);

    private static readonly Dictionary<string, RemotePlugin> RemoteList = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, SignedPlugin> Origins = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, (string Stamp, string Hash)> TreeCache = new(StringComparer.OrdinalIgnoreCase);
    private static readonly ConcurrentQueue<DownloadResult> Downloaded = new();
    private static readonly HashSet<string> InFlight = new(StringComparer.OrdinalIgnoreCase);
    private static Task? _fetch;
    private static FetchResult? _fetched;
    private static string _lastFetchError = "";

    public static string RemoteStatus { get; private set; } = "";

    // Only packages made by publish.ps1 carry this mark; local and dev builds never fetch.
    public static bool PublicBuild { get; } = typeof(PluginManager).Assembly.GetCustomAttributes(typeof(System.Reflection.AssemblyMetadataAttribute), false)
        .OfType<System.Reflection.AssemblyMetadataAttribute>().Any(a => a.Key == "ChaosGateBuild" && a.Value == "public");

    public static string? RemoteOff { get; } = PluginSignature.RemoteOffReason(PublicBuild, OfficialKeys.Ed25519.Length);

    public static bool RemoteActive => State.RemoteSource && RemoteOff == null;

    public static bool IsDownloading(string name) => InFlight.Contains(name);
    public static bool Checking => _fetch is { IsCompleted: false };
    private static bool _remoteChecked;

    private static string OriginsDir => Path.Combine(Host.HomeDir, "plugin-origins");
    private static string DownloadsDir => Path.Combine(Host.HomeDir, "downloads");

    public static void CheckForUpdates()
    {
        if (!RemoteActive || Checking)
            return;
        var url = State.RemoteUrl;
        if (!PluginSignature.AllowedUrl(url))
        {
            RemoteStatus = "Update check failed: the plugin list address is not a ChaosGate release on GitHub.";
            return;
        }
        RemoteHttp.UserAgentVersion = Host.Version;
        RemoteStatus = "Checking for updates...";
        _fetch = Task.Run(() => Fetch(url));
    }

    public static void SourcesChanged()
    {
        SaveState();
        Rescan();
        if (!RemoteActive)
            RemoteStatus = "";
        else if (!_remoteChecked)
            CheckForUpdates();
    }

    private static async Task Fetch(string url)
    {
        FetchResult result;
        try
        {
            var bytes = await RemoteHttp.GetBytes(url, PluginSignature.MaxRepoBytes, RepoTimeout).ConfigureAwait(false);
            var repo = JsonSerializer.Deserialize<PluginRepo>(bytes, PluginSignature.Json) ?? throw new JsonException("empty");
            if (repo.Format != 1)
                throw new JsonException($"unknown format {repo.Format}");
            var list = new List<RemotePlugin>();
            foreach (var p in (repo.Plugins ?? new List<SignedPlugin>()).Take(MaxRemotePlugins))
            {
                if (p == null)
                    continue;
                PluginSignature.Normalize(p);
                var problem = PluginSignature.Check(p, OfficialKeys.Ed25519);
                if (problem == null && !PluginSignature.AllowedUrl(p.DownloadUrl))
                    problem = "download address is not a ChaosGate release on GitHub";
                list.Add(new RemotePlugin(p, problem));
            }
            result = new FetchResult(list, null);
        }
        catch (JsonException ex)
        {
            result = new FetchResult(null, "the plugin list is not valid: " + ex.Message);
        }
        catch (Exception ex)
        {
            result = new FetchResult(null, ex.Message);
        }
        Volatile.Write(ref _fetched, result);
    }

    // Render thread, every frame.
    private static void TickRemote()
    {
        try
        {
            if (Volatile.Read(ref _fetched) != null && Interlocked.Exchange(ref _fetched, null) is { } r)
                ApplyFetch(r);
            while (Downloaded.TryDequeue(out var d))
                FinishDownload(d);
        }
        catch (Exception ex)
        {
            Host.Log("remote plugins: " + ex);
        }
    }

    private static void ApplyFetch(FetchResult r)
    {
        if (r.Error != null)
        {
            RemoteStatus = "Update check failed: " + r.Error;
            if (r.Error != _lastFetchError)
                Host.Log("plugin update check failed: " + r.Error);
            _lastFetchError = r.Error;
            return;
        }
        _lastFetchError = "";
        _remoteChecked = true;
        RemoteList.Clear();
        foreach (var p in r.Plugins!)
        {
            var name = p.Entry.InternalName;
            if (!PluginSignature.ValidName(name))
            {
                Host.Log("plugin list: skipped an entry with an invalid name");
                continue;
            }
            if (p.Problem == "signed by an unknown key")
            {
                // A newer key than this build knows: hidden here, shown by an updated ChaosGate.
                Host.Log($"plugin list: {name} {Clip(p.Entry.Version)} skipped: signed by a key this build does not have");
                continue;
            }
            if (!p.Verified)
                Host.Log($"plugin list: {name} {Clip(p.Entry.Version)} refused: {p.Problem}");
            if (RemoteList.TryGetValue(name, out var old) && (old.Verified && !p.Verified
                || old.Verified == p.Verified && old.Manifest.ParsedVersion >= p.Manifest.ParsedVersion))
                continue;
            RemoteList[name] = p;
        }
        if (!RemoteActive)
            return;
        Rescan();
        var updates = 0;
        foreach (var e in Entries.Values.ToList())
        {
            if (!e.UpdateAvailable || !e.OfferIsRemote)
                continue;
            updates++;
            var key = e.Remote!.Key;
            if (State.AutoUpdateRemote)
            {
                if (e.TriedRemote != key)
                {
                    e.TriedRemote = key;
                    StartDownload(e, false);
                }
            }
            else if (e.NotifiedRemote != key)
            {
                e.NotifiedRemote = key;
                Notifications.Add("Update available", $"{e.Display.Name} {e.Offer!.Version}. Open UPDATES to install it.");
            }
        }
        var official = RemoteList.Values.Count(p => p.Verified);
        var refused = RemoteList.Count - official;
        RemoteStatus = $"Checked at {DateTime.Now:HH:mm}: {official} official"
                       + (refused > 0 ? $", {refused} refused" : "")
                       + (updates > 0 ? $", {updates} update(s)" : ", no updates");
    }

    private static string Clip(string s) => new(s.Where(c => !char.IsControl(c)).Take(32).ToArray());

    /// <summary>Installs or updates from whichever source offers the newest version this ChaosGate can load.</summary>
    public static void InstallOffer(PluginEntry e, bool enable)
    {
        var offer = e.Offer;
        if (offer == null || e.Downloading)
            return;
        if (e.OfferIsRemote)
        {
            StartDownload(e, enable);
            return;
        }
        var fresh = e.Installed == null;
        if (!Install(e, offer))
            return;
        if (enable)
            SetEnabled(e, true);
        if (fresh && e.Error == null)
            Notifications.Add("Installed", $"{offer.Name} {offer.Version}", NotifyKind.Success);
    }

    private static void StartDownload(PluginEntry e, bool enable)
    {
        if (e.Remote is not { Verified: true } r || e.Downloading)
            return;
        InFlight.Add(r.Entry.InternalName);
        e.InstallError = null;
        var entry = r.Entry;
        var root = DownloadsDir;
        var tag = Guid.NewGuid().ToString("N")[..8];
        Host.Log($"downloading {entry.InternalName} {entry.Version}");
        Task.Run(async () =>
        {
            string? dir = null, problem;
            var zip = Path.Combine(root, $"{entry.InternalName}-{entry.Version}-{tag}.zip");
            var dest = Path.Combine(root, $"{entry.InternalName}-{entry.Version}-{tag}");
            try
            {
                Directory.CreateDirectory(root);
                await RemoteHttp.GetFile(entry.DownloadUrl, zip, entry.Size, ZipTimeout).ConfigureAwait(false);
                problem = PluginSignature.ExtractChecked(zip, entry, dest);
                if (problem == null)
                    dir = dest;
            }
            catch (Exception ex)
            {
                problem = "download failed: " + ex.Message;
            }
            finally
            {
                try { File.Delete(zip); }
                catch (Exception) { }
            }
            Downloaded.Enqueue(new DownloadResult(entry, enable, dir, problem));
        });
    }

    private static void FinishDownload(DownloadResult d)
    {
        var name = d.Entry.InternalName;
        Entries.TryGetValue(name, out var e);
        try
        {
            InFlight.Remove(name);
            if (d.Problem == null && d.Dir != null && !RemoteActive)
                return;
            // Checked again here, right before the copy, so nothing changed the folder since the worker checked it.
            if (d.Problem == null && d.Dir != null && PluginSignature.TreeHash(d.Dir) != d.Entry.TreeSha256)
                d = d with { Problem = "unpacked files changed before install" };
            if (d.Problem != null || d.Dir == null)
            {
                Host.Log($"{name} {d.Entry.Version}: not installed: {d.Problem}");
                if (e != null)
                    e.InstallError = "Not installed: " + d.Problem;
                Notifications.Add("Plugin not installed", $"{name} {d.Entry.Version}: {d.Problem}", NotifyKind.Error);
                return;
            }
            if (e == null)
                return;
            var m = PluginManifest.Read(d.Dir);
            if (m == null)
            {
                e.InstallError = "Not installed: plugin.json could not be read";
                return;
            }
            // An update that finishes after an uninstall, or after a newer copy arrived, is dropped.
            if (e.Installed == null ? !d.Enable : e.Installed.ParsedVersion >= m.ParsedVersion)
                return;
            var fresh = e.Installed == null;
            SaveOrigin(d.Entry);
            if (!Install(e, m))
                return;
            if (d.Enable)
                SetEnabled(e, true);
            if (e.Error == null)
                Notifications.Add(fresh ? "Installed" : "Plugin updated", $"{m.Name} {m.Version}", NotifyKind.Success);
            else
                Notifications.Add("Plugin update failed", $"{m.Name} {m.Version}: {e.Error}", NotifyKind.Error);
        }
        finally
        {
            try
            {
                if (d.Dir != null && Directory.Exists(d.Dir))
                    Directory.Delete(d.Dir, true);
            }
            catch (Exception ex)
            {
                Host.Log($"{name}: download folder left: {ex.Message}");
            }
        }
    }

    // A signed entry per installed official plugin, so the badge survives restarts without a network check.
    private static void LoadOrigins()
    {
        Origins.Clear();
        try
        {
            if (!Directory.Exists(OriginsDir))
                return;
            foreach (var f in Directory.GetFiles(OriginsDir, "*.json"))
            {
                try
                {
                    var p = JsonSerializer.Deserialize<SignedPlugin>(File.ReadAllText(f), PluginSignature.Json);
                    if (p == null)
                        continue;
                    PluginSignature.Normalize(p);
                    if (PluginSignature.Check(p, OfficialKeys.Ed25519) is { } bad)
                    {
                        Host.Log($"origin record {Path.GetFileName(f)} ignored: {bad}");
                        continue;
                    }
                    Origins[p.InternalName] = p;
                }
                catch (Exception ex)
                {
                    Host.Log($"origin record {Path.GetFileName(f)} unreadable: {ex.Message}");
                }
            }
        }
        catch (Exception ex)
        {
            Host.Log("origin records unreadable: " + ex.Message);
        }
    }

    // Leftovers of downloads cut short by a crash or exit. Called before anything is queued.
    private static void CleanDownloads()
    {
        try
        {
            if (Directory.Exists(DownloadsDir))
                Directory.Delete(DownloadsDir, true);
        }
        catch (Exception ex)
        {
            Host.Log("downloads folder not cleared: " + ex.Message);
        }
    }

    private static void SaveOrigin(SignedPlugin p)
    {
        try
        {
            Directory.CreateDirectory(OriginsDir);
            var path = Path.Combine(OriginsDir, p.InternalName + ".json");
            File.WriteAllText(path + ".tmp", JsonSerializer.Serialize(p, PluginSignature.Json));
            File.Move(path + ".tmp", path, overwrite: true);
            Origins[p.InternalName] = p;
        }
        catch (Exception ex)
        {
            Host.Log($"{p.InternalName}: origin record not saved: {ex.Message}");
        }
    }

    private static void ForgetOrigin(string name)
    {
        Origins.Remove(name);
        if (!PluginSignature.ValidName(name))
            return;
        try { File.Delete(Path.Combine(OriginsDir, name + ".json")); }
        catch (Exception) { }
    }

    private static void UpdateOfficial()
    {
        foreach (var e in Entries.Values)
        {
            e.InstalledOfficial = e.Installed != null && MatchesSigned(e.Installed, e.Remote);
            e.AvailableOfficial = e.Available != null && MatchesSigned(e.Available, e.Remote);
        }
    }

    private static bool MatchesSigned(PluginManifest m, RemotePlugin? remote)
    {
        string? tree = null;
        foreach (var s in new[] { remote is { Verified: true } r ? r.Entry : null, Origins.GetValueOrDefault(m.InternalName) })
        {
            if (s == null || s.Version != m.Version || !s.InternalName.Equals(m.InternalName, StringComparison.OrdinalIgnoreCase))
                continue;
            tree ??= TreeHashCached(m.Directory);
            if (tree == s.TreeSha256)
                return true;
        }
        return false;
    }

    private static string TreeHashCached(string dir)
    {
        try
        {
            long count = 0, size = 0, newest = 0;
            foreach (var f in new DirectoryInfo(dir).EnumerateFiles("*", SearchOption.AllDirectories))
            {
                count++;
                size += f.Length;
                newest = Math.Max(newest, f.LastWriteTimeUtc.Ticks);
            }
            var stamp = $"{count}/{size}/{newest}";
            if (TreeCache.TryGetValue(dir, out var c) && c.Stamp == stamp)
                return c.Hash;
            var hash = PluginSignature.TreeHash(dir);
            TreeCache[dir] = (stamp, hash);
            return hash;
        }
        catch (Exception)
        {
            return "";
        }
    }

    public static string SourceOf(PluginEntry e) =>
        e.Installed != null ? (e.InstalledOfficial ? "Official release" : "Local files, not signed")
        : e.OfferIsRemote ? "Official release on GitHub"
        : e.OfferOfficial ? "Local folder, matches the official release"
        : "Local folder, not signed";
}
