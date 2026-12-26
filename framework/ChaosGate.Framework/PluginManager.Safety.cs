using System.Diagnostics;
using System.Security.Cryptography;

namespace ChaosGate;

/// <summary>Why an installed plugin is not loaded.</summary>
internal sealed record PluginHold(string Badge, bool Bad, string Text);

// Revocations from the signed plugin list and the per-plugin game version gate.
internal static partial class PluginManager
{
    public const string WaitingText = "Waiting for an update for this game version.";
    public const string ConflictText = "Not loaded because an official plugin has this name or one very like it.";

    private static ListStore? _listStore, _testingStore, _updatesStore;
    private static ClientBlock? _overlayOff;
    private static string? _clientVersion, _clientSha;
    private static readonly HashSet<string> HoldLogged = new(StringComparer.OrdinalIgnoreCase);
    private static readonly HashSet<string> HeldNames = new(StringComparer.OrdinalIgnoreCase);

    private static ListStore Lists => _listStore ??= new ListStore(Path.Combine(Host.HomeDir, "plugin-list.json"), OfficialKeys.Ed25519);
    private static ListStore TestingLists => _testingStore ??= new ListStore(Path.Combine(Host.HomeDir, "plugin-list-testing.json"), OfficialKeys.Ed25519, SignedLists.Testing);
    private static ListStore UpdatesLists => _updatesStore ??= new ListStore(Path.Combine(Host.HomeDir, "plugin-list-updates.json"), OfficialKeys.Updates, SignedLists.Updates);

    public static ListHeader? ListHeader => Lists.Header;
    public static ListHeader? TestingHeader => TestingLists.Header;

    // The cached list is read in every build, so revocations hold offline and with the GitHub source off.
    private static void LoadListCache()
    {
        foreach (var (store, what) in new[] { (Lists, "plugin list"), (TestingLists, "testing list"), (UpdatesLists, "updates list") })
        {
            if (store.Load() is { } bad)
                Host.Log($"cached {what} ignored: {bad}");
            else if (store.Header is { } h && h.Revoked.Count > 0)
                Host.Log($"{what} {h.Serial}: {h.Revoked.Count} revocation(s)");
        }
        LoadOverlaySafety();
        Invalidate();
    }

    // The launcher's saved kill list. Checked here too, because a game started from the official launcher skips the launcher's check.
    private static void LoadOverlaySafety()
    {
        var store = new SafetyStore(Path.Combine(Host.HomeDir, "overlay-safety.json"), OfficialKeys.Ed25519);
        if (store.Load() is { } bad)
        {
            Host.Log("overlay kill list ignored: " + bad);
            return;
        }
        _overlayOff = SignedLists.OverlayOffFor(store.Current, ClientVersionText, ClientSha);
        if (_overlayOff == null)
            return;
        Host.Log($"plugins off for client '{ClientVersionText}': {_overlayOff.Reason}");
        Notifications.Add("Plugins are off", OverlayOffText, NotifyKind.Warning);
    }

    private static string OverlayOffText =>
        (_overlayOff!.Client.Length == 0 ? "Plugins are off. " : "Plugins are off for this game version. ") + Sentence(_overlayOff.Reason);

    /// <summary>The running client's file version, for example "v0.1.720a"; empty when unknown.</summary>
    public static string ClientVersionText => _clientVersion ??= ReadClientVersion();

    private static string ReadClientVersion()
    {
        try
        {
            return Environment.ProcessPath is { } exe ? FileVersionInfo.GetVersionInfo(exe).FileVersion?.Trim() ?? "" : "";
        }
        catch (Exception)
        {
            return "";
        }
    }

    // Hashed only when a plugin names a client by hash.
    private static string ClientSha()
    {
        if (_clientSha != null)
            return _clientSha;
        try
        {
            using var f = new FileStream(Environment.ProcessPath!, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            _clientSha = Convert.ToHexString(SHA256.HashData(f)).ToLowerInvariant();
        }
        catch (Exception)
        {
            _clientSha = "";
        }
        return _clientSha;
    }

    // Answers per manifest object, dropped whenever OfferEpoch moves. Render thread only.
    private static readonly Dictionary<PluginManifest, Revocation?> RevokedMemo = new();
    private static readonly Dictionary<PluginManifest, bool> ClientMemo = new();
    private static readonly Dictionary<PluginManifest, SignedPlugin?> ListedMemo = new();
    private static int _memoEpoch = -1;

    // False off the render thread, where callers get a fresh answer and nothing is stored.
    private static bool CheckMemo()
    {
        if (!IsRenderThread)
            return false;
        if (_memoEpoch == OfferEpoch)
            return true;
        RevokedMemo.Clear();
        ClientMemo.Clear();
        ListedMemo.Clear();
        _memoEpoch = OfferEpoch;
        return true;
    }

    // Revocations apply to every copy; testing-list ones spare versions the main list released.
    public static Revocation? RevokedBy(PluginManifest m)
    {
        var memo = CheckMemo();
        if (memo && RevokedMemo.TryGetValue(m, out var r))
            return r;
        r = SignedLists.RevokedFor(m.InternalName, m.Version, Lists.Header, Released(m.InternalName), TestingLists.Header);
        if (memo)
            RevokedMemo[m] = r;
        return r;
    }

    private static List<string>? Released(string name)
    {
        var main = SignedLists.ReleasedIn(Lists.Repo, name);
        if (main != null && ListedUpdate(name) is { } u)
        {
            main.Add(u.Version);
            main.AddRange((u.History ?? new List<PluginHistory>()).Select(h => h.Version));
        }
        return main;
    }

    // The updates list says nothing about a plugin it may not update.
    private static SignedPlugin? ListedUpdate(string name)
    {
        static SignedPlugin? In(PluginRepo? repo, string n) => repo?.Plugins.FirstOrDefault(p => p.InternalName.Equals(n, StringComparison.OrdinalIgnoreCase));
        return In(UpdatesLists.Repo, name) is { } u && SignedLists.UpdateRefusal(In(Lists.Repo, name), u) == null ? u : null;
    }

    public static bool ForThisGame(PluginManifest m)
    {
        var memo = CheckMemo();
        if (memo && ClientMemo.TryGetValue(m, out var ok))
            return ok;
        ok = SignedLists.ClientMatches(m.Clients, ClientVersionText, ClientSha);
        if (memo)
            ClientMemo[m] = ok;
        return ok;
    }

    // Revoked copies are held whatever their source; the game version gate holds official copies only, so local work still loads.
    public static PluginHold? HoldOf(PluginEntry e)
    {
        var m = e.Installed;
        if (m == null)
            return null;
        var render = IsRenderThread;
        if (render && e.HoldEpoch == OfferEpoch && ReferenceEquals(e.HoldFor, m) && e.HoldOfficial == e.InstalledOfficial)
            return e.HoldCached;
        var hold = _overlayOff != null ? new PluginHold("PAUSED", false, OverlayOffText)
            : RevokedBy(m) is { } r ? new PluginHold("REVOKED", true, "Revoked: " + Sentence(r.Reason))
            : e.NameConflict ? new PluginHold("CONFLICT", false, ConflictText)
            : e.InstalledOfficial && !ForThisGame(m) ? new PluginHold("WAITING", false, WaitingText) : null;
        if (!render)
            return hold;
        e.HoldCached = hold;
        e.HoldFor = m;
        e.HoldOfficial = e.InstalledOfficial;
        e.HoldEpoch = OfferEpoch;
        return hold;
    }

    public static bool Offerable(PluginEntry e, PluginManifest m) =>
        Accepts(m.ApiLevel) && RevokedBy(m) == null && (ForThisGame(m) || !IsSignedCopy(e, m));

    private static bool IsSignedCopy(PluginEntry e, PluginManifest m) =>
        (e.Remote is { Verified: true } r && ReferenceEquals(r.Manifest, m)) || (ReferenceEquals(m, e.Available) && e.AvailableOfficial);

    /// <summary>Completes a sentence that starts with "Version X" or "This plugin", without the final period.</summary>
    public static string NotOffered(PluginEntry e, PluginManifest m) =>
        RevokedBy(m) is { } r ? "was revoked: " + Sentence(r.Reason).TrimEnd('.')
        : !Accepts(m.ApiLevel) ? Refusal(m.ApiLevel)
        : "is waiting for an update for this game version";

    private static string Sentence(string s) => s.TrimEnd().EndsWith('.') ? s.TrimEnd() : s.TrimEnd() + ".";

    // Load refuses a held plugin; logged once per plugin, version and reason.
    private static bool Held(PluginEntry e)
    {
        if (HoldOf(e) is not { } h)
            return false;
        if (HoldLogged.Add($"{e.InternalName} {e.Installed!.Version} {h.Text}"))
            Host.Log($"{e.InternalName} {e.Installed.Version}: not loaded: {h.Text}");
        return true;
    }

    // After every rescan: a plugin that became held (new revocation, or found to be official for another game version) stops;
    // one whose hold was lifted loads again if it is switched on.
    private static void SyncHolds()
    {
        UpdateConflicts();
        foreach (var e in Entries.Values.ToList())
        {
            if (HoldOf(e) is not { } h)
            {
                if (HeldNames.Remove(e.InternalName) && !e.Loaded && e.Error == null && e.Installed != null && IsEnabled(e))
                {
                    Host.Log($"{e.InternalName} {e.Installed.Version}: no longer held, loading");
                    LoadSoon(e);
                }
                continue;
            }
            HeldNames.Add(e.InternalName);
            if (!e.Loaded)
                continue;
            Host.Log($"{e.InternalName} {e.Installed!.Version}: stopped: {h.Text}");
            Unload(e);
            Notifications.Add(h.Bad ? "Plugin revoked" : h.Badge == "CONFLICT" ? "Plugin held" : "Plugin paused", $"{e.Display.Name}: {h.Text}", NotifyKind.Error);
        }
    }

    // Render thread. Null when taken, else why the fetched list was refused (older, or a different list with the same serial).
    private static string? AcceptList(PluginRepo verified, byte[] raw, string? track)
    {
        var refused = (track switch { SignedLists.Testing => TestingLists, SignedLists.Updates => UpdatesLists, _ => Lists }).Accept(verified, raw, out var saveError);
        Invalidate();
        if (refused != null)
            return refused;
        if (saveError != null)
            Host.Log((track ?? "plugin") + " list cache not saved: " + saveError);
        return null;
    }

    /// <summary>The signed entry for this name and version from the accepted lists (current or cached), for Released and History.</summary>
    public static SignedPlugin? ListedEntry(PluginManifest m)
    {
        var memo = CheckMemo();
        if (memo && ListedMemo.TryGetValue(m, out var hit))
            return hit;
        hit = Find(Lists.Repo) ?? (ListedUpdate(m.InternalName) is { } u && u.Version == m.Version ? u : null) ?? Find(TestingLists.Repo);
        if (memo)
            ListedMemo[m] = hit;
        return hit;

        SignedPlugin? Find(PluginRepo? repo)
        {
            if (repo != null)
                foreach (var p in repo.Plugins)
                    if (p.InternalName.Equals(m.InternalName, StringComparison.OrdinalIgnoreCase) && p.Version == m.Version)
                        return p;
            return null;
        }
    }
}
