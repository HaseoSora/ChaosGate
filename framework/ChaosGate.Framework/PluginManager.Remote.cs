using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text.Json;

namespace ChaosGate;

internal sealed class RemotePlugin
{
    public RemotePlugin(SignedPlugin entry, string? problem)
    {
        Entry = entry;
        Problem = problem;
        Manifest = ManifestOf(entry);
    }

    public static PluginManifest ManifestOf(SignedPlugin entry) =>
        new()
        {
            InternalName = entry.InternalName,
            Name = entry.Name.Length > 0 ? entry.Name : entry.InternalName,
            Author = entry.Author,
            Version = entry.Version,
            Description = entry.Description,
            Tags = entry.Tags,
            ApiLevel = entry.ApiLevel,
            Changelog = entry.Changelog,
            Clients = entry.Clients,
        };

    public SignedPlugin Entry { get; }
    public PluginManifest Manifest { get; }

    // Null when the signature checks out; otherwise the plugin is shown but never installed.
    public string? Problem { get; }
    public bool Verified => Problem == null;
    public bool Testing => Entry.Track == SignedLists.Testing;
    public string Key => Entry.InternalName + " " + Entry.Version + " " + Entry.Sha256;
}

// Official plugins from a signed list on GitHub. Network and unpacking run on worker tasks; everything that
// touches entries or installs runs on the render thread in TickRemote.
internal static partial class PluginManager
{
    public const string DefaultRemoteUrl = "https://" + PluginSignature.PluginReleaseHome + "download/plugins/pluginmaster.json";
    private static readonly TimeSpan RepoTimeout = TimeSpan.FromSeconds(15), ZipTimeout = TimeSpan.FromSeconds(90);
    private const int MaxRemotePlugins = 500;

    private sealed record ListFetch(List<RemotePlugin>? Plugins, string? Error, PluginRepo? Repo = null, byte[]? Raw = null, bool Missing = false);
    private sealed record DownloadResult(SignedPlugin Entry, bool Enable, string? Dir, string? Problem, ThirdPartyOffer? Third = null, string Tree = "",
        string? Replaces = null);

    private static readonly Dictionary<string, RemotePlugin> RemoteList = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, RemotePlugin> TestingList = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, RemotePlugin> UpdatesList = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, SignedPlugin> Origins = new(StringComparer.OrdinalIgnoreCase);
    private static readonly Dictionary<string, (string Stamp, string Hash)> TreeCache = new(StringComparer.OrdinalIgnoreCase);
    private static readonly ConcurrentQueue<DownloadResult> Downloaded = new();
    private static readonly HashSet<string> InFlight = new(StringComparer.OrdinalIgnoreCase);
    private static Task? _fetch;
    private static ListFetch? _fetchedMain, _fetchedTesting, _fetchedUpdates;
    private static bool _mainApplied, _mainPending, _officialFailed;
    private static readonly HashSet<string> StableNames = new(StringComparer.OrdinalIgnoreCase);
    private static string _lastFetchError = "", _lastTestingError = "", _lastUpdatesError = "";
    private static string? _testingProblem;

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
        CheckThirdParty();
        if (!RemoteActive || Checking)
            return;
        var url = State.RemoteUrl;
        if (!PluginSignature.PluginUrl(url))
        {
            RemoteStatus = "Update check failed: the plugin list address is not a ChaosGate release on GitHub.";
            OfficialFailed();
            return;
        }
        RemoteHttp.UserAgentVersion = Host.Version;
        RemoteStatus = "Checking for updates...";
        _mainApplied = false;
        _mainPending = true;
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

    // The lists load in parallel. The testing list is read even with testing off, for its revocations.
    private static async Task Fetch(string url)
    {
        var main = FetchList(url, null);
        var testing = FetchList(SignedLists.TestingUrl(url), SignedLists.Testing);
        var updates = OfficialKeys.Updates.Length > 0 ? FetchList(SignedLists.UpdatesUrl(url), SignedLists.Updates) : Task.FromResult(new ListFetch(null, null, Missing: true));
        _ = main.ContinueWith(t => Volatile.Write(ref _fetchedMain, t.Result), TaskContinuationOptions.ExecuteSynchronously);
        _ = testing.ContinueWith(t => Volatile.Write(ref _fetchedTesting, t.Result), TaskContinuationOptions.ExecuteSynchronously);
        _ = updates.ContinueWith(t => Volatile.Write(ref _fetchedUpdates, t.Result), TaskContinuationOptions.ExecuteSynchronously);
        await Task.WhenAll(main, testing, updates).ConfigureAwait(false);
    }

    private static async Task<ListFetch> FetchList(string url, string? track)
    {
        try
        {
            var bytes = await RemoteHttp.GetBytes(url, PluginSignature.MaxRepoBytes, RepoTimeout).ConfigureAwait(false);
            var repo = SignedLists.ParseRepo(bytes);
            // The header signs every entry, so a list with dropped or swapped entries is refused as a whole.
            if (SignedLists.CheckList(repo, OfficialKeys.For(track), track) is { } bad)
                return new ListFetch(null, bad);
            var list = new List<RemotePlugin>();
            foreach (var p in repo.Plugins.Take(MaxRemotePlugins))
            {
                p.Track = track;
                var problem = PluginSignature.Check(p, OfficialKeys.For(track));
                if (problem == null && !PluginSignature.PluginUrl(p.DownloadUrl))
                    problem = "download address is not a ChaosGate release on GitHub";
                list.Add(new RemotePlugin(p, problem));
            }
            return new ListFetch(list, null, repo, bytes);
        }
        catch (RemoteHttp.NotFoundException) when (track != null)
        {
            return new ListFetch(null, null, Missing: true);
        }
        catch (JsonException ex)
        {
            return new ListFetch(null, (track != null ? $"the {track} list" : "the plugin list") + " is not valid: " + ex.Message);
        }
        catch (Exception ex)
        {
            return new ListFetch(null, ex.Message);
        }
    }

    // Render thread, every frame.
    private static void TickRemote()
    {
        try
        {
            var changed = Volatile.Read(ref _fetchedTesting) != null && Interlocked.Exchange(ref _fetchedTesting, null) is { } t && ApplyTesting(t);
            changed |= Volatile.Read(ref _fetchedUpdates) != null && Interlocked.Exchange(ref _fetchedUpdates, null) is { } u && ApplyUpdates(u);
            if (changed)
            {
                if (_mainApplied && RemoteActive)
                {
                    Rescan();
                    OfferUpdates();
                }
                else
                    Refresh();
            }
            if (Volatile.Read(ref _fetchedMain) != null && Interlocked.Exchange(ref _fetchedMain, null) is { } m)
                ApplyMain(m);
            TickThirdParty();
            while (Downloaded.TryDequeue(out var d))
                FinishDownload(d);
            TickReplace();
        }
        catch (Exception ex)
        {
            Host.Log("remote plugins: " + ex);
        }
    }

    private static void ApplyMain(ListFetch m)
    {
        _mainPending = false;
        var problem = m.Error ?? AcceptList(m.Repo!, m.Raw!, null);
        if (problem != null)
        {
            RemoteStatus = "Update check failed: " + problem + (m.Error == null ? "." : "");
            if (problem != _lastFetchError)
                Host.Log("plugin update check failed: " + problem + (m.Error == null ? $" (list {m.Repo!.List!.Serial}, last seen {ListHeader?.Serial})" : ""));
            _lastFetchError = problem;
            OfficialFailed();
            return;
        }
        _lastFetchError = "";
        _officialFailed = false;
        _remoteChecked = true;
        _mainApplied = true;
        Fill(RemoteList, m.Plugins!, "plugin list");
        StableNames.Clear();
        foreach (var p in m.Repo!.Plugins)
            StableNames.Add(p.InternalName);
        if (!RemoteActive)
        {
            SyncHolds();
            if (ThirdPartyWaiting)
                Rescan();
            return;
        }
        Rescan();
        OfferUpdates();
        AnnounceThirdParty();
    }

    // Third-party offers waited for this check; with no list read this session they now use the cached one, if any.
    private static void OfficialFailed()
    {
        _officialFailed = true;
        if (ThirdPartyLists.Count == 0)
            return;
        Rescan();
        AnnounceThirdParty();
    }

    // Starts automatic installs or announces updates, once per offered version, and sets the status line.
    private static void OfferUpdates()
    {
        var updates = 0;
        foreach (var e in Entries.Values.ToList())
        {
            if (!e.UpdateAvailable || !e.OfferIsRemote)
                continue;
            updates++;
            var key = e.Remote!.Key;
            if (State.AutoUpdateRemote && MayInstallUnasked(e))
            {
                // A local copy still running would refuse the download; the key is tried at the next check instead.
                if (e.TriedRemote != key && !e.Installing)
                {
                    e.TriedRemote = key;
                    StartDownload(e, false);
                }
            }
            else if (e.NotifiedRemote != key)
            {
                e.NotifiedRemote = key;
                Notifications.AddGrouped("update", "Update available", "{0} updates available", $"{e.Display.Name} {e.Offer!.Version}", "Open UPDATES to install.", key: e.InternalName);
            }
        }
        var official = RemoteList.Values.Count(p => p.Verified);
        var refused = RemoteList.Count - official;
        var testingCount = TestingList.Values.Count(p => p.Verified);
        RemoteStatus = $"Checked at {DateTime.Now:HH:mm}: {official} official"
                       + (State.Testing && testingCount > 0 ? $", {testingCount} testing" : "")
                       + (refused > 0 ? $", {refused} refused" : "")
                       + (updates > 0 ? $", {updates} update{(updates == 1 ? "" : "s")}" : ", no updates")
                       + (State.Testing && _testingProblem != null ? $". Testing list: {_testingProblem}" : "");
    }

    private static void Refresh()
    {
        if (RemoteActive)
            Rescan();
        else
            SyncHolds();
    }

    // True when the testing entries or revocations changed. A missing testing list (none published) is not an error.
    private static bool ApplyTesting(ListFetch t)
    {
        if (t.Missing)
        {
            _testingProblem = null;
            if (TestingList.Count == 0)
                return false;
            TestingList.Clear();
            return true;
        }
        var problem = t.Error ?? AcceptList(t.Repo!, t.Raw!, SignedLists.Testing);
        _testingProblem = problem;
        if (problem != null)
        {
            if (problem != _lastTestingError)
                Host.Log("testing list refused: " + problem);
            _lastTestingError = problem;
            return false;
        }
        _lastTestingError = "";
        Fill(TestingList, t.Plugins!, "testing list");
        return true;
    }

    // True when the updates changed. Without this list the main list still works, so a failure is only logged.
    private static bool ApplyUpdates(ListFetch u)
    {
        if (u.Missing)
        {
            var had = UpdatesList.Count > 0;
            UpdatesList.Clear();
            return had;
        }
        var problem = u.Error ?? AcceptList(u.Repo!, u.Raw!, SignedLists.Updates);
        if (problem != null && problem != _lastUpdatesError)
            Host.Log("updates list refused: " + problem);
        _lastUpdatesError = problem ?? "";
        if (problem != null)
            return false;
        Fill(UpdatesList, u.Plugins!, "updates list");
        return true;
    }

    // The main list's entry, or the owner's later version of it when this ChaosGate and game can use that one.
    private static RemotePlugin? StableOf(string name)
    {
        var main = RemoteList.GetValueOrDefault(name);
        return main is { Verified: true } && UpdatesList.GetValueOrDefault(name) is { Verified: true } u
               && SignedLists.UpdateRefusal(main.Entry, u.Entry) == null && RevokedBy(u.Manifest) == null
               && Accepts(u.Manifest.ApiLevel) && ForThisGame(u.Manifest) ? u : main;
    }

    // One entry per plugin: a verified one before a refused one, then the higher version.
    private static void Fill(Dictionary<string, RemotePlugin> into, List<RemotePlugin> plugins, string what)
    {
        into.Clear();
        foreach (var p in plugins)
        {
            var name = p.Entry.InternalName;
            if (!PluginSignature.ValidName(name))
            {
                Host.Log($"{what}: skipped an entry with an invalid name");
                continue;
            }
            if (p.Problem == "signed by an unknown key")
            {
                // A newer key than this build knows: hidden here, shown by an updated ChaosGate.
                Host.Log($"{what}: {name} {Clip(p.Entry.Version)} skipped: signed by a key this build does not have");
                continue;
            }
            if (!p.Verified)
                Host.Log($"{what}: {name} {Clip(p.Entry.Version)} refused: {p.Problem}");
            if (into.TryGetValue(name, out var old) && (old.Verified && !p.Verified
                || old.Verified == p.Verified && old.Manifest.ParsedVersion >= p.Manifest.ParsedVersion))
                continue;
            into[name] = p;
        }
    }

    // Render thread, from Rescan. A testing-only plugin gets an entry only while testing versions are on.
    private static void AssignRemote()
    {
        foreach (var name in RemoteList.Keys.Union(TestingList.Keys, StringComparer.OrdinalIgnoreCase).ToList())
        {
            var st = StableOf(name);
            var te = TestingList.GetValueOrDefault(name);
            var pick = SignedLists.PickTrack(st is { Verified: true } ? st.Entry.Version : null, StableListed(name),
                te is { Verified: true } ? te.Entry.Version : null, State.Testing, OptedIn(name));
            var offered = pick == TrackPick.Testing ? te : st;
            if (offered == null && !Entries.ContainsKey(name))
                continue;
            var e = Get(name);
            e.StableRemote = st;
            e.TestingRemote = te;
            e.Remote = offered;
        }
    }

    // Fails closed: with no main list seen yet, every plugin counts as named by it, so testing versions need the opt-in.
    private static bool StableListed(string name) =>
        RemoteList.ContainsKey(name) || StableNames.Contains(name) || SignedLists.VersionIn(Lists.Repo, name) != null
        || !_remoteChecked && Lists.Repo == null;

    /// <summary>Automatic updates and Update all: a testing version only for an opted-in plugin.</summary>
    public static bool MayInstallUnasked(PluginEntry e) =>
        !e.OfferIsRemote || SignedLists.MayAutoInstall(e.Remote!.Testing, OptedIn(e.InternalName));

    public static bool OptedIn(string name) => State.TestingPlugins.Contains(name, StringComparer.OrdinalIgnoreCase);

    /// <summary>Updates that Update all leaves out: testing versions of plugins not opted in to testing versions.</summary>
    public static int SkippedTesting
    {
        get
        {
            var n = 0;
            foreach (var e in Entries.Values)
                if (e.UpdateAvailable && !MayInstallUnasked(e))
                    n++;
            return n;
        }
    }

    /// <summary>A line for the UPDATES page when SkippedTesting is not zero, else null.</summary>
    public static string? SkippedTestingText => SkippedTesting switch
    {
        0 => null,
        1 => "Update all skips 1 testing update. Install it from its card, or turn on testing versions for that plugin.",
        var n => $"Update all skips {n} testing updates. Install them from their cards, or turn on testing versions for those plugins.",
    };

    /// <summary>Starts every update Update all may install and returns how many testing updates it left out.</summary>
    public static int UpdateAll()
    {
        var skipped = 0;
        foreach (var e in Entries.Values.Where(e => e.UpdateAvailable).ToList())
        {
            if (MayInstallUnasked(e))
                InstallOffer(e, false);
            else
                skipped++;
        }
        foreach (var e in Entries.Values.Where(e => !e.UpdateAvailable && e.Content?.Start != null).ToList())
            StartContent(e);
        return skipped;
    }

    public static void StartContent(PluginEntry e)
    {
        try { e.Content?.Start?.Invoke(); }
        catch (Exception ex) { e.PluginContext?.Log.Error(ex, "update could not start"); }
    }

    public static void SetOptIn(PluginEntry e, bool on)
    {
        State.TestingPlugins.RemoveAll(n => n.Equals(e.InternalName, StringComparison.OrdinalIgnoreCase));
        if (on)
            State.TestingPlugins.Add(e.InternalName);
        SaveState();
        Rescan();
    }

    public static void SetTesting(bool on)
    {
        State.Testing = on;
        SaveState();
        Rescan();
    }

    public static readonly string IssuesUrl = "https://" + PluginSignature.PluginRepoHome + "issues";

    // The browser opens off the render thread.
    public static void OpenIssues() =>
        Task.Run(() =>
        {
            try
            {
                Process.Start(new ProcessStartInfo(IssuesUrl) { UseShellExecute = true })?.Dispose();
            }
            catch (Exception ex)
            {
                Host.Log("could not open the issues page: " + ex.Message);
            }
        });

    private static string Clip(string s) => new(s.Where(c => !char.IsControl(c)).Take(32).ToArray());

    /// <summary>Installs or updates from whichever source offers the newest version this ChaosGate can load.</summary>
    public static void InstallOffer(PluginEntry e, bool enable)
    {
        var offer = e.Offer;
        if (offer == null || e.Busy || e.NameConflict)
            return;
        if (e.OfferIsThirdParty)
        {
            StartThirdPartyDownload(e, enable);
            return;
        }
        if (e.OfferIsRemote)
        {
            // Installing a testing-only plugin opts it in, so its testing updates keep coming.
            if (e.Remote!.Testing && !OptedIn(e.InternalName))
            {
                State.TestingPlugins.Add(e.InternalName);
                SaveState();
            }
            StartDownload(e, enable);
            return;
        }
        var fresh = e.Installed == null;
        Install(e, offer, (cur, ok) =>
        {
            if (!ok)
                return;
            if (enable)
                SetEnabled(cur, true);
            if (fresh && cur.Error == null)
                Notifications.AddGrouped("installed", "Installed", "{0} plugins installed", $"{offer.Name} {offer.Version}", kind: NotifyKind.Success, key: offer.InternalName);
        });
    }

    private static void StartDownload(PluginEntry e, bool enable)
    {
        if (e.Remote is not { Verified: true } r || e.Busy || RevokedBy(r.Manifest) != null)
            return;
        Download(e, r.Entry, enable, null);
    }

    // Official entries are checked against their signature, third-party ones against their listed size and SHA-256.
    private static void Download(PluginEntry e, SignedPlugin entry, bool enable, ThirdPartyOffer? third, string? replaces = null)
    {
        InFlight.Add(entry.InternalName);
        e.InstallError = null;
        var root = DownloadsDir;
        var tag = Guid.NewGuid().ToString("N")[..8];
        Host.Log($"downloading {entry.InternalName} {entry.Version}" + (third != null ? " from " + third.RepoUrl : ""));
        Task.Run(async () =>
        {
            string? dir = null, problem;
            var tree = "";
            var zip = Path.Combine(root, $"{entry.InternalName}-{entry.Version}-{tag}.zip");
            var dest = Path.Combine(root, $"{entry.InternalName}-{entry.Version}-{tag}");
            try
            {
                Directory.CreateDirectory(root);
                if (third == null)
                {
                    await RemoteHttp.GetFile(entry.DownloadUrl, zip, entry.Size, ZipTimeout).ConfigureAwait(false);
                    problem = PluginSignature.ExtractChecked(zip, entry, dest);
                }
                else
                {
                    await RemoteHttp.GetFileThirdParty(entry.DownloadUrl, zip, entry.Size, ZipTimeout).ConfigureAwait(false);
                    problem = ThirdParty.ExtractChecked(zip, entry, dest, out tree);
                }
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
            Downloaded.Enqueue(new DownloadResult(entry, enable, dir, problem, third, tree, replaces));
        });
    }

    private static void FinishDownload(DownloadResult d)
    {
        var name = d.Entry.InternalName;
        Entries.TryGetValue(name, out var e);
        var handedOver = false;
        try
        {
            // A source switched off or removed while downloading installs nothing.
            if (d.Problem == null && d.Dir != null && (d.Third == null ? !RemoteActive : !State.Repos.Contains(d.Third.RepoUrl, StringComparer.Ordinal)))
                return;
            if (d.Problem != null || d.Dir == null)
            {
                Host.Log($"{name} {d.Entry.Version}: not installed: {d.Problem}");
                if (e != null)
                    e.InstallError = "Not installed: " + d.Problem;
                Notifications.Add("Plugin not installed", $"{(d.Entry.Name.Length > 0 ? d.Entry.Name : name)} {d.Entry.Version}: {d.Problem}", NotifyKind.Error);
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
            // The folder and record follow m, so it must be the entry that was checked.
            if (m.InternalName != name || m.Version != d.Entry.Version)
            {
                e.InstallError = "Not installed: plugin.json does not match the list entry";
                Host.Log($"{name} {d.Entry.Version}: not installed, plugin.json names {m.InternalName} {m.Version}");
                return;
            }
            // An update that finishes after an uninstall, or after a newer copy arrived, is dropped.
            if (d.Replaces == null && (e.Installed == null ? !d.Enable : e.Installed.ParsedVersion >= m.ParsedVersion))
                return;
            if (d.Replaces != null && !StillConflicted(d.Replaces))
            {
                Host.Log($"{name} {m.Version}: not installed, {d.Replaces} is no longer in conflict");
                return;
            }
            if (RevokedBy(m) is { } revoked)
            {
                e.InstallError = $"Not installed: version {m.Version} was revoked.";
                Host.Log($"{m.InternalName} {m.Version}: not installed, revoked: {revoked.Reason}");
                return;
            }
            if (d.Third != null && ThirdPartyInstallRefusal(e, d.Third, m.Name) is { } refused)
            {
                e.InstallError = "Not installed: " + refused + ".";
                Host.Log($"{m.InternalName} {m.Version}: not installed from {d.Third.RepoUrl}: {refused}");
                return;
            }
            var fresh = e.Installed == null;
            // The copy is checked against the signed file list, or the unpacked third-party one, before it replaces anything.
            handedOver = StartCopy(e, m, (cur, ok) =>
            {
                var shown = $"{m.Name} {m.Version}" + (d.Third != null ? " (third-party)" : "");
                if (ok && d.Enable)
                    SetEnabled(cur, true);
                // A replace shows its toast once the third-party copy is gone.
                if (d.Replaces != null)
                    Replaced(d.Replaces, cur, ok, ok && cur.Error == null ? shown : null);
                if (!ok || d.Replaces != null && cur.Error == null)
                    return;
                if (cur.Error != null)
                    Notifications.Add("Plugin update failed", $"{m.Name} {m.Version}: {cur.Error}", NotifyKind.Error);
                else if (fresh)
                    Notifications.AddGrouped("installed", "Installed", "{0} plugins installed", shown, kind: NotifyKind.Success, key: m.InternalName);
                else
                    Notifications.AddGrouped("updated", "Plugin updated", "{0} plugins updated", shown, kind: NotifyKind.Success, key: m.InternalName);
            }, expectTree: d.Third != null ? d.Tree : d.Entry.TreeSha256, cleanup: d.Dir, releaseInFlight: true,
                origin: d.Third == null ? d.Entry : null, third: d.Third, thirdOrigin: d.Third != null ? ThirdOriginFor(m, d.Third, d.Tree) : null,
                settingsAside: d.Replaces != null && string.Equals(d.Replaces, name, StringComparison.OrdinalIgnoreCase));
        }
        finally
        {
            if (!handedOver)
            {
                InFlight.Remove(name);
                if (d.Dir != null)
                    Discard(name, d.Dir);
                if (d.Replaces != null)
                    Replaced(d.Replaces, e, false);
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
                    var t = Perf.Now;
                    var bad = PluginSignature.Check(p, OfficialKeys.For(p.Track));
                    _signatureTicks += Perf.Now - t;
                    if (bad != null)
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
            var match = e.Installed != null ? SignedMatch(e.Installed, e) : null;
            e.InstalledOfficial = match != null;
            e.InstalledTesting = match?.Track == SignedLists.Testing;
            e.AvailableOfficial = e.Available != null && SignedMatch(e.Available, e) != null;
            RecordOrigin(e, match);
            UpdateThirdParty(e);
        }
        SyncHolds();
    }

    // An installed copy that matches a current signed entry keeps that entry, so its badges and holds survive going offline.
    private static void RecordOrigin(PluginEntry e, SignedPlugin? match)
    {
        if (match == null || e.Installed is not { } m || Origins.TryGetValue(m.InternalName, out var o) && ReferenceEquals(o, match))
            return;
        if (o != null && o.Version == match.Version && o.TreeSha256 == match.TreeSha256 && o.Track == match.Track)
            return;
        SaveOrigin(match);
    }

    // The signed entry whose files this copy has: the main list first, so a promoted version is not shown as testing.
    private static SignedPlugin? SignedMatch(PluginManifest m, PluginEntry e)
    {
        string? tree = null;
        foreach (var s in new[] { e.StableRemote is { Verified: true } a ? a.Entry : null, e.TestingRemote is { Verified: true } b ? b.Entry : null,
                     RemoteList.GetValueOrDefault(m.InternalName) is { Verified: true } c ? c.Entry : null,
                     Origins.GetValueOrDefault(m.InternalName) })
        {
            if (s == null || s.Version != m.Version || !s.InternalName.Equals(m.InternalName, StringComparison.OrdinalIgnoreCase))
                continue;
            tree ??= TreeHashCached(m.Directory);
            if (tree == s.TreeSha256)
                return s;
        }
        return null;
    }

    private static string TreeHashCached(string dir)
    {
        try
        {
            var stamp = PluginFiles.Stamp(dir, tree: true);
            if (TreeCache.TryGetValue(dir, out var c) && c.Stamp == stamp)
                return c.Hash;
            var t = Perf.Now;
            var hash = PluginSignature.TreeHash(dir);
            _treeTicks += Perf.Now - t;
            TreeCache[dir] = (stamp, hash);
            return hash;
        }
        catch (Exception)
        {
            return "";
        }
    }

    public static string SourceOf(PluginEntry e) =>
        e.Installed != null ? (e.InstalledTesting ? "Official testing version" : e.InstalledOfficial ? "Official release" : e.InstalledThirdParty ?? "Local files, not signed")
        : e.OfferIsRemote ? (e.Remote!.Testing ? "Official testing version on GitHub" : "Official release on GitHub")
        : e.OfferIsThirdParty ? e.ThirdParty!.Label
        : e.OfferOfficial ? "Local folder, matches the official release"
        : "Local folder, not signed";
}
