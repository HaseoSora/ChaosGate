using System.Collections.Concurrent;
using System.Text.Json;

namespace ChaosGate;

internal sealed class ThirdPartyOffer
{
    public ThirdPartyOffer(SignedPlugin entry, string repoUrl)
    {
        Entry = entry;
        RepoUrl = repoUrl;
        RepoName = PluginManager.RepoName(repoUrl);
        Host = ThirdParty.HostOf(repoUrl);
        Label = ThirdParty.LabelPrefix + RepoName;
        Manifest = RemotePlugin.ManifestOf(entry);
    }

    public SignedPlugin Entry { get; }
    public string RepoUrl { get; }
    public string RepoName { get; }
    public string Host { get; }
    public string Label { get; }
    public PluginManifest Manifest { get; }
    public string Key => RepoUrl + " " + Entry.InternalName + " " + Entry.Version + " " + Entry.Sha256;
}

// Each third-party list loads on its own worker task, so a slow or broken one never holds up the official list or the frame.
internal static partial class PluginManager
{
    private static readonly Dictionary<string, Dictionary<string, ThirdPartyOffer>> ThirdPartyLists = new(StringComparer.Ordinal);
    private static readonly Dictionary<string, string> ThirdPartyStatus = new(StringComparer.Ordinal);
    private static readonly Dictionary<string, ThirdPartyOrigin> ThirdOrigins = new(StringComparer.OrdinalIgnoreCase);
    private static readonly ConcurrentQueue<ThirdPartyList> ThirdPartyFetched = new();
    private static readonly HashSet<string> ThirdPartyFetching = new(StringComparer.Ordinal);
    private static readonly Dictionary<string, string> RepoNames = new(StringComparer.Ordinal);

    private static string ThirdOriginsDir => Path.Combine(Host.HomeDir, "plugin-origins-third-party");

    /// <summary>Third-party lists are loaded but nothing is offered until an official list says which names are taken.</summary>
    public static bool ThirdPartyWaiting { get; private set; }

    /// <summary>True while third-party offers wait for an official list check that is still to come.</summary>
    public static bool OfficialListPending => OfficialCheckRunning || RemoteActive && !_remoteChecked && !_officialFailed;

    private static bool OfficialCheckRunning => RemoteActive && _mainPending;

    public static string RepoStatus(string url) => ThirdPartyStatus.GetValueOrDefault(url, "");

    /// <summary>ThirdParty.RepoName, read once per address.</summary>
    public static string RepoName(string url)
    {
        if (!RepoNames.TryGetValue(url, out var name))
        {
            if (RepoNames.Count > 4 * ThirdParty.MaxRepos)
                RepoNames.Clear();
            RepoNames[url] = name = ThirdParty.RepoName(url);
        }
        return name;
    }

    /// <summary>Adds a repository and starts reading it. Null when added, else the reason.</summary>
    public static string? AddRepo(string input)
    {
        var url = ThirdParty.NormalizeUrl(input, out var problem);
        if (url == null)
            return problem;
        if (PluginSignature.PluginUrl(url) || PluginSignature.AppUrl(url))
            return "This address belongs to ChaosGate.";
        if (State.Repos.Contains(url, StringComparer.Ordinal))
            return "This repository is already added.";
        if (State.Repos.Count >= ThirdParty.MaxRepos)
            return $"At most {ThirdParty.MaxRepos} repositories can be added.";
        State.Repos.Add(url);
        SaveState();
        Host.Log("third-party repository added: " + url);
        FetchRepo(url);
        return null;
    }

    public static void RemoveRepo(string url)
    {
        if (State.Repos.RemoveAll(u => u == url) == 0)
            return;
        SaveState();
        ThirdPartyLists.Remove(url);
        ThirdPartyStatus.Remove(url);
        Host.Log("third-party repository removed: " + url);
        Rescan();
        Notifications.Add("Repository removed", ThirdParty.RemoveNote, NotifyKind.Info);
    }

    private static void CheckThirdParty()
    {
        foreach (var url in State.Repos)
            FetchRepo(url);
    }

    private static void FetchRepo(string url)
    {
        if (!ThirdPartyFetching.Add(url))
            return;
        ThirdPartyStatus[url] = "Checking...";
        RemoteHttp.UserAgentVersion = Host.Version;
        Task.Run(async () => ThirdPartyFetched.Enqueue(await ThirdParty.Fetch(url, RemoteHttp.GetBytesThirdParty, RepoTimeout).ConfigureAwait(false)));
    }

    // Render thread, from TickRemote. A failed check keeps the last list read this session.
    private static void TickThirdParty()
    {
        if (ThirdPartyFetched.IsEmpty)
            return;
        var changed = false;
        while (ThirdPartyFetched.TryDequeue(out var r))
        {
            ThirdPartyFetching.Remove(r.Url);
            if (!State.Repos.Contains(r.Url, StringComparer.Ordinal))
                continue;
            if (r.Plugins == null)
            {
                var why = ClipError(r.Error ?? "unknown error");
                ThirdPartyStatus[r.Url] = "Failed: " + why;
                Host.Log($"third-party repository {r.Url}: {why}");
                continue;
            }
            ThirdPartyLists[r.Url] = r.Plugins.ToDictionary(kv => kv.Key, kv => new ThirdPartyOffer(kv.Value, r.Url), StringComparer.OrdinalIgnoreCase);
            var count = r.Plugins.Count == 1 ? "1 plugin" : $"{r.Plugins.Count} plugins";
            ThirdPartyStatus[r.Url] = count + (r.Refused > 0 ? $", {r.Refused} refused" : "");
            Host.Log($"third-party repository {r.Url}: {count}" + (r.Refused > 0 ? $", {r.Refused} malformed entries refused" : ""));
            changed = true;
        }
        if (!changed)
            return;
        Rescan();
        AnnounceThirdParty();
    }

    // Updates from third-party repositories are never installed unasked.
    private static void AnnounceThirdParty()
    {
        foreach (var e in Entries.Values)
        {
            if (!e.UpdateAvailable || !e.OfferIsThirdParty)
                continue;
            var key = e.ThirdParty!.Key;
            if (e.NotifiedRemote == key)
                continue;
            e.NotifiedRemote = key;
            Notifications.AddGrouped("update", "Update available", "{0} updates available", $"{e.Display.Name} {e.Offer!.Version} (third-party)", "Open UPDATES to install.", key: e.InternalName);
        }
    }

    // Render thread, from Rescan after the official offers.
    private static void AssignThirdParty()
    {
        ThirdPartyWaiting = false;
        if (ThirdPartyLists.Count == 0)
            return;
        if (!OfficialNamesKnown)
        {
            ThirdPartyWaiting = true;
            return;
        }
        var official = OfficialNames();
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var list in ThirdPartyLists.Values)
            names.UnionWith(list.Keys);
        foreach (var name in names)
        {
            Entries.TryGetValue(name, out var e);
            // A copy whose files are not the ones a repository sent gets no third-party updates.
            if (e?.Installed is { } m && ThirdOriginOf(m) == null)
                continue;
            var url = ThirdParty.PickRepo(name, e?.Installed != null, ThirdOrigins.GetValueOrDefault(name)?.RepoUrl, State.Repos,
                (u, n) => ThirdPartyLists.TryGetValue(u, out var l) && l.TryGetValue(n, out var o) && official.Taken(o.Entry.InternalName, ThirdParty.DisplayName(o.Entry)) == null,
                official.Names.Contains);
            if (url != null)
                (e ?? Get(name)).ThirdParty = ThirdPartyLists[url][name];
        }
    }

    // Fails closed: waits for a running official check, and a cached list counts only once this session's check failed.
    private static bool OfficialNamesKnown =>
        !OfficialCheckRunning && (_remoteChecked || Lists.Repo != null && (!RemoteActive || _officialFailed));

    // Display holds ThirdParty.Keys.
    private sealed record OfficialNameSets(HashSet<string> Names, HashSet<string> Display)
    {
        public bool IsDisplay(string name) => ThirdParty.Keys(name).Any(Display.Contains);

        public string? Taken(string internalName, string displayName) => ThirdParty.NameTaken(internalName, displayName, Names.Contains, IsDisplay);
    }

    // Internal and display names of every official plugin this session knows, read or cached.
    private static OfficialNameSets OfficialNames()
    {
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var display = new HashSet<string>(StringComparer.Ordinal);
        void Add(SignedPlugin p)
        {
            names.Add(p.InternalName);
            display.UnionWith(ThirdParty.Keys(p.InternalName));
            if (p.Name.Length > 0)
                display.UnionWith(ThirdParty.Keys(p.Name));
        }
        foreach (var p in RemoteList.Values.Concat(TestingList.Values))
            Add(p.Entry);
        foreach (var p in Origins.Values)
            Add(p);
        foreach (var p in (Lists.Repo?.Plugins ?? new()).Concat(TestingLists.Repo?.Plugins ?? new()))
            Add(p);
        names.UnionWith(StableNames);
        display.UnionWith(StableNames.SelectMany(ThirdParty.Keys));
        return new OfficialNameSets(names, display);
    }

    // shownName is the unpacked plugin.json Name, once there is one.
    private static string? ThirdPartyRefusal(SignedPlugin p, string? shownName = null)
    {
        if (!OfficialNamesKnown)
            return "the official plugin list is not loaded yet";
        var official = OfficialNames();
        return ThirdParty.Refusal(p, official.Names.Contains, official.IsDisplay,
            (n, v) => SignedLists.RevokedFor(n, v, Lists.Header, SignedLists.ReleasedIn(Lists.Repo, n), TestingLists.Header))
            ?? (shownName != null && official.IsDisplay(shownName) ? "an official plugin has this display name" : null);
    }

    private static string? OriginRefusal(PluginEntry e, ThirdPartyOffer t) =>
        e.Installed != null && !ThirdParty.SameUrl(ThirdOrigins.GetValueOrDefault(e.InternalName)?.RepoUrl, t.RepoUrl)
            ? "the installed copy did not come from this repository" : null;

    private static void StartThirdPartyDownload(PluginEntry e, bool enable)
    {
        if (e.ThirdParty is not { } t || e.Busy)
            return;
        if (ThirdPartyInstallRefusal(e, t) is { } why)
        {
            e.InstallError = "Not installed: " + why + ".";
            Host.Log($"{t.Entry.InternalName} {t.Entry.Version}: not installed from {t.RepoUrl}: {why}");
            return;
        }
        Download(e, t.Entry, enable, t);
    }

    // Checked before the download, after it and again before the copy replaces anything. Null when it may be installed.
    private static string? ThirdPartyInstallRefusal(PluginEntry e, ThirdPartyOffer t, string? shownName = null) =>
        !State.Repos.Contains(t.RepoUrl, StringComparer.Ordinal) ? "the repository was removed"
        : ThirdPartyRefusal(t.Entry, shownName) ?? OriginRefusal(e, t);

    private static ThirdPartyOrigin ThirdOriginFor(PluginManifest m, ThirdPartyOffer t, string tree) =>
        new() { InternalName = m.InternalName, Version = m.Version, RepoUrl = t.RepoUrl, TreeSha256 = tree };

    // The record of a copy whose files are the ones its repository sent, else null. The scan worker hashes these trees.
    private static ThirdPartyOrigin? ThirdOriginOf(PluginManifest m) =>
        ThirdOrigins.TryGetValue(m.InternalName, out var o) && o.Version == m.Version && TreeHashCached(m.Directory) == o.TreeSha256 ? o : null;

    private static void UpdateThirdParty(PluginEntry e)
    {
        var o = e.Installed is { } m && !e.InstalledOfficial ? ThirdOriginOf(m) : null;
        e.InstalledThirdPartyRepo = o != null ? ThirdParty.HostOf(o.RepoUrl) : null;
        e.InstalledThirdParty = o != null ? ThirdParty.LabelPrefix + RepoName(o.RepoUrl) : null;
    }

    private static string ClipError(string s) => new(s.Where(c => !char.IsControl(c)).Take(120).ToArray());

    private static void LoadThirdOrigins()
    {
        ThirdOrigins.Clear();
        try
        {
            if (!Directory.Exists(ThirdOriginsDir))
                return;
            foreach (var f in Directory.GetFiles(ThirdOriginsDir, "*.json"))
            {
                try
                {
                    var o = JsonSerializer.Deserialize<ThirdPartyOrigin>(File.ReadAllText(f), PluginSignature.Json);
                    if (o == null || !PluginSignature.ValidName(o.InternalName ?? "") || Path.GetFileNameWithoutExtension(f) != o.InternalName
                        || ThirdParty.NormalizeUrl(o.RepoUrl ?? "", out _) != o.RepoUrl)
                    {
                        Host.Log($"third-party origin record {Path.GetFileName(f)} ignored");
                        continue;
                    }
                    o.Version ??= "";
                    o.TreeSha256 ??= "";
                    ThirdOrigins[o.InternalName] = o;
                }
                catch (Exception ex)
                {
                    Host.Log($"third-party origin record {Path.GetFileName(f)} unreadable: {ex.Message}");
                }
            }
        }
        catch (Exception ex)
        {
            Host.Log("third-party origin records unreadable: " + ex.Message);
        }
    }

    private static void SaveThirdOrigin(ThirdPartyOrigin o)
    {
        try
        {
            Directory.CreateDirectory(ThirdOriginsDir);
            var path = Path.Combine(ThirdOriginsDir, o.InternalName + ".json");
            File.WriteAllText(path + ".tmp", JsonSerializer.Serialize(o, PluginSignature.Json));
            File.Move(path + ".tmp", path, overwrite: true);
            ThirdOrigins[o.InternalName] = o;
        }
        catch (Exception ex)
        {
            Host.Log($"{o.InternalName}: third-party origin record not saved: {ex.Message}");
        }
    }

    private static void ForgetThirdOrigin(string name)
    {
        ThirdOrigins.Remove(name);
        if (!PluginSignature.ValidName(name))
            return;
        try
        {
            var path = Path.Combine(ThirdOriginsDir, name + ".json");
            if (File.Exists(path))
                File.Delete(path);
        }
        catch (Exception) { }
    }
}
