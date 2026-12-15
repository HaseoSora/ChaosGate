using System.Collections.Concurrent;
using System.Text.Json;

namespace ChaosGate;

internal sealed class ThirdPartyOffer
{
    public ThirdPartyOffer(SignedPlugin entry, string repoUrl)
    {
        Entry = entry;
        RepoUrl = repoUrl;
        RepoName = ThirdParty.RepoName(repoUrl);
        Label = ThirdParty.LabelPrefix + RepoName;
        Manifest = RemotePlugin.ManifestOf(entry);
    }

    public SignedPlugin Entry { get; }
    public string RepoUrl { get; }
    public string RepoName { get; }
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

    private static string ThirdOriginsDir => Path.Combine(Host.HomeDir, "plugin-origins-third-party");

    public static bool ThirdPartyChecking => ThirdPartyFetching.Count > 0;

    /// <summary>Third-party lists are loaded but nothing is offered until an official list says which names are taken.</summary>
    public static bool ThirdPartyWaiting { get; private set; }

    public static string RepoStatus(string url) => ThirdPartyStatus.GetValueOrDefault(url, "");

    /// <summary>Adds a repository and starts reading it. Null when added, else the reason.</summary>
    public static string? AddRepo(string input)
    {
        var url = ThirdParty.NormalizeUrl(input, out var problem);
        if (url == null)
            return problem;
        if (PluginSignature.PluginUrl(url) || PluginSignature.AppUrl(url))
            return "This is the official plugin list.";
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
            Notifications.AddGrouped("update", "Update available", "{0} updates available", $"{e.Display.Name} {e.Offer!.Version}", "Open UPDATES to install.", key: e.InternalName);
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
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var list in ThirdPartyLists.Values)
            names.UnionWith(list.Keys);
        foreach (var name in names)
        {
            Entries.TryGetValue(name, out var e);
            var url = ThirdParty.PickRepo(name, e?.Installed != null, ThirdOrigins.GetValueOrDefault(name)?.RepoUrl, State.Repos,
                (u, n) => ThirdPartyLists.TryGetValue(u, out var l) && l.ContainsKey(n), IsOfficialName);
            if (url != null)
                (e ?? Get(name)).ThirdParty = ThirdPartyLists[url][name];
        }
    }

    // Fails closed: with no official list read this session or cached, no name counts as free.
    private static bool OfficialNamesKnown => _remoteChecked || Lists.Repo != null;

    private static bool IsOfficialName(string name) =>
        RemoteList.ContainsKey(name) || TestingList.ContainsKey(name) || StableNames.Contains(name) || Origins.ContainsKey(name)
        || SignedLists.VersionIn(Lists.Repo, name) != null || SignedLists.VersionIn(TestingLists.Repo, name) != null;

    private static string? ThirdPartyRefusal(SignedPlugin p) =>
        !OfficialNamesKnown ? "the official plugin list is not loaded yet"
        : ThirdParty.Refusal(p, IsOfficialName,
            (n, v) => SignedLists.RevokedFor(n, v, Lists.Header, SignedLists.ReleasedIn(Lists.Repo, n), TestingLists.Header));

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

    // Checked before the download and again before the copy. Null when it may be installed.
    private static string? ThirdPartyInstallRefusal(PluginEntry e, ThirdPartyOffer t) => ThirdPartyRefusal(t.Entry) ?? OriginRefusal(e, t);

    private static ThirdPartyOrigin ThirdOriginFor(PluginManifest m, ThirdPartyOffer t, string tree) =>
        new() { InternalName = m.InternalName, Version = m.Version, RepoUrl = t.RepoUrl, TreeSha256 = tree };

    // The label of an installed copy whose files are the ones its repository sent, else null.
    private static string? InstalledThirdPartyLabel(PluginEntry e)
    {
        if (e.Installed is not { } m || e.InstalledOfficial || !ThirdOrigins.TryGetValue(m.InternalName, out var o) || o.Version != m.Version)
            return null;
        return TreeHashCached(m.Directory) == o.TreeSha256 ? ThirdParty.Label(o.RepoUrl) : null;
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
