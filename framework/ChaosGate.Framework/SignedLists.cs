using System.Globalization;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace ChaosGate;

internal sealed class Revocation
{
    public string InternalName { get; set; } = "";
    // Highest revoked version, or "all".
    public string UpTo { get; set; } = "";
    public string Reason { get; set; } = "";
}

/// <summary>Signed header of pluginmaster.json. Its signature also covers every entry's name, version, zip hash and clients.</summary>
internal sealed class ListHeader
{
    // "testing" for pluginmaster-testing.json, "updates" for pluginmaster-updates.json, absent for the main list; it selects the signing domain.
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Track { get; set; }
    public long Serial { get; set; }
    public string Generated { get; set; } = "";
    public List<Revocation> Revoked { get; set; } = new();
    public string KeyId { get; set; } = "";
    public string Signature { get; set; } = "";
}

internal sealed class ClientBlock
{
    public string Client { get; set; } = "";
    public string Reason { get; set; } = "";
}

/// <summary>Signed block in chaosgate-release.json: game versions the launcher starts without the overlay.</summary>
internal sealed class SafetyList
{
    public long Serial { get; set; }
    public string Generated { get; set; } = "";
    public List<ClientBlock> OverlayOffForClients { get; set; } = new();
    public string KeyId { get; set; } = "";
    public string Signature { get; set; } = "";
}

internal enum TrackPick { None, Stable, Testing }

internal static partial class SignedLists
{
    public const int MaxRevoked = 500, MaxBlocks = 100, MaxClients = 16, MaxReason = 200, MaxHistory = 20, MaxHistoryLine = 200;
    public const string All = "all";
    public const string Testing = "testing";
    // Later versions of listed plugins by other authors, signed on GitHub with OfficialKeys.Updates.
    public const string Updates = "updates";
    public const string OurAuthor = "ChaosGate";
    public const string StableListName = "pluginmaster.json", TestingListName = "pluginmaster-testing.json", UpdatesListName = "pluginmaster-updates.json";
    public const string WrongTrack = "the plugin list is for the other track";
    public const string OlderList = "the plugin list is older than the last one seen";
    public const string SameSerialDiffers = "the plugin list differs from the last one seen with the same serial";
    public const string UnknownClient = "The game version could not be read.";

    private const string ListDomain = "chaosgate-list-1";
    private const string TestingListDomain = "chaosgate-testing-list-1";
    private const string UpdatesListDomain = "chaosgate-updates-list-1";
    private const string SafetyDomain = "chaosgate-safety-1";

    // A client version as the exe reports it ("v0.1.720a" is stored as "0.1.720a"), or the exe's SHA-256.
    [GeneratedRegex(@"^([0-9][0-9a-z._\-]{0,31}|[0-9a-f]{64})$")]
    private static partial Regex ClientPattern();

    [GeneratedRegex(@"^[0-9a-f]{64}$")]
    private static partial Regex HashPattern();

    public static string NormalizeClient(string c)
    {
        c = (c ?? "").Trim().ToLowerInvariant();
        return c.StartsWith('v') ? c[1..] : c;
    }

    public static bool ValidClient(string c) => ClientPattern().IsMatch(NormalizeClient(c));

    public static bool ValidReason(string r) => r.Length is > 0 and <= MaxReason && !r.Any(char.IsControl);

    public static bool ValidTime(string t) =>
        DateTimeOffset.TryParseExact(t, "yyyy-MM-dd'T'HH:mm:ss'Z'", CultureInfo.InvariantCulture, DateTimeStyles.AssumeUniversal, out _);

    public static string Now() => DateTime.UtcNow.ToString("yyyy-MM-dd'T'HH:mm:ss'Z'", CultureInfo.InvariantCulture);

    public static string Today() => DateTime.UtcNow.ToString("yyyy-MM-dd", CultureInfo.InvariantCulture);

    public static bool ValidDate(string d) =>
        DateTime.TryParseExact(d, "yyyy-MM-dd", CultureInfo.InvariantCulture, DateTimeStyles.None, out _);

    public static bool ValidHistoryLine(string s) => s.Length <= MaxHistoryLine && !s.Any(char.IsControl);

    public static bool IsTesting(ListHeader? h) => h?.Track == Testing;

    /// <summary>Normalises the entries and gives each the track of its list header; an entry's own Track field is ignored.</summary>
    public static void MarkTrack(PluginRepo repo)
    {
        var track = repo.List?.Track is Testing or Updates ? repo.List.Track : null;
        foreach (var p in repo.Plugins)
        {
            PluginSignature.Normalize(p);
            p.Track = track;
        }
    }

    /// <summary>The testing list next to a main list address.</summary>
    public static string TestingUrl(string listUrl) => listUrl[..(listUrl.LastIndexOf('/') + 1)] + TestingListName;

    /// <summary>The updates list next to a main list address.</summary>
    public static string UpdatesUrl(string listUrl) => listUrl[..(listUrl.LastIndexOf('/') + 1)] + UpdatesListName;

    /// <summary>Null when update may stand in for main, the plugin's verified entry in the main list, else the reason.
    /// The updates key can therefore not add a plugin, rename one, or touch ours.</summary>
    public static string? UpdateRefusal(SignedPlugin? main, SignedPlugin update)
    {
        if (main == null || main.InternalName != update.InternalName)
            return "it is not in the main list";
        if (main.Author.Trim().Length == 0 || main.Author.Trim().Equals(OurAuthor, StringComparison.OrdinalIgnoreCase))
            return "it is not a plugin by another author";
        if (main.Author != update.Author || main.Name != update.Name)
            return "its name or author differs from the main list";
        return CompareVersions(update.Version, main.Version) > 0 ? null : "the main list has this version or a higher one";
    }

    /// <summary>Which list's entry a plugin is offered from; versions are those of verified entries. A testing version needs the testing setting,
    /// plus the opt-in when the main list names the plugin at all (stableListed), and replaces a stable version only when higher.</summary>
    public static TrackPick PickTrack(string? stable, bool stableListed, string? testing, bool receiveTesting, bool optedIn)
    {
        if (testing != null && receiveTesting && (!stableListed && stable == null
                                                  || optedIn && (stable == null || CompareVersions(testing, stable) > 0)))
            return TrackPick.Testing;
        return stable != null ? TrackPick.Stable : TrackPick.None;
    }

    /// <summary>Automatic updates never install a testing version for a plugin that is not opted in.</summary>
    public static bool MayAutoInstall(bool testing, bool optedIn) => !testing || optedIn;

    /// <summary>A testing-list revocation spares the versions in stableReleased (from ReleasedIn), so it never pulls a stable release;
    /// null stableReleased applies it in full, as a main-list revocation always is.</summary>
    public static Revocation? RevokedFor(string name, string version, ListHeader? stable, IReadOnlyCollection<string>? stableReleased, ListHeader? testing) =>
        RevokedBy(stable, name, version)
        ?? (stableReleased == null || !stableReleased.Any(v => CompareVersions(v, version) == 0) ? RevokedBy(testing, name, version) : null);

    /// <summary>Versions a list has released for the plugin: its entry and the entry's signed history; null when the list lacks it.</summary>
    public static List<string>? ReleasedIn(PluginRepo? repo, string name)
    {
        var e = repo?.Plugins.FirstOrDefault(p => p.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase));
        if (e == null)
            return null;
        var versions = new List<string> { e.Version };
        if (e.History != null)
            versions.AddRange(e.History.Select(h => h.Version));
        return versions;
    }

    /// <summary>The plugin's version in a list, or null when the list does not have it.</summary>
    public static string? VersionIn(PluginRepo? repo, string name) =>
        repo?.Plugins.FirstOrDefault(p => p.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase))?.Version;

    /// <summary>True when clients is empty or names the running client by version or exe hash.</summary>
    public static bool ClientMatches(IReadOnlyCollection<string>? clients, string version, Func<string> sha256)
    {
        if (clients == null || clients.Count == 0)
            return true;
        var v = NormalizeClient(version);
        string? hash = null;
        foreach (var c in clients)
        {
            var n = NormalizeClient(c);
            if (HashPattern().IsMatch(n))
            {
                hash ??= NormalizeClient(sha256());
                if (n == hash)
                    return true;
            }
            else if (v.Length > 0 && n == v)
                return true;
        }
        return false;
    }

    /// <summary>Dotted versions compared with missing parts as 0; an invalid version sorts first.</summary>
    public static int CompareVersions(string a, string b)
    {
        static long[]? Parse(string v)
        {
            if (!PluginSignature.ValidVersion(v))
                return null;
            var parts = new long[4];
            var split = v.Split('.');
            for (var i = 0; i < split.Length; i++)
                if (!long.TryParse(split[i], NumberStyles.None, CultureInfo.InvariantCulture, out parts[i]))
                    return null;
            return parts;
        }
        var x = Parse(a);
        var y = Parse(b);
        if (x == null || y == null)
            return (x == null ? 0 : 1) - (y == null ? 0 : 1);
        for (var i = 0; i < 4; i++)
            if (x[i] != y[i])
                return x[i].CompareTo(y[i]);
        return 0;
    }

    public static Revocation? RevokedBy(ListHeader? h, string name, string version) =>
        h?.Revoked.FirstOrDefault(r => r.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase)
                                       && (r.UpTo == All || CompareVersions(version, r.UpTo) <= 0));

    // ---- plugin list ----

    /// <summary>Parses pluginmaster.json the way the client reads it: nulls dropped, entries normalised.</summary>
    public static PluginRepo ParseRepo(byte[] json)
    {
        var repo = JsonSerializer.Deserialize<PluginRepo>(json, PluginSignature.Json) ?? throw new JsonException("empty");
        if (repo.Format != 1)
            throw new JsonException($"unknown format {repo.Format}");
        repo.Plugins = (repo.Plugins ?? new List<SignedPlugin>()).Where(p => p != null).ToList();
        if (repo.List != null)
            Normalize(repo.List);
        MarkTrack(repo);
        return repo;
    }

    public static void Normalize(ListHeader h)
    {
        h.Generated ??= "";
        h.KeyId ??= "";
        h.Signature ??= "";
        h.Revoked = (h.Revoked ?? new List<Revocation>()).Where(r => r != null).ToList();
        foreach (var r in h.Revoked)
        {
            r.InternalName ??= "";
            r.UpTo ??= "";
            r.Reason ??= "";
        }
    }

    // Entries in a fixed order, so the signature does not depend on how the file lists them.
    public static byte[] ListPayload(ListHeader h, IEnumerable<SignedPlugin> entries)
    {
        var inv = CultureInfo.InvariantCulture;
        var f = new List<string> { h.Track switch { Testing => TestingListDomain, Updates => UpdatesListDomain, _ => ListDomain }, h.Serial.ToString(inv), h.Generated, h.Revoked.Count.ToString(inv) };
        foreach (var r in h.Revoked)
            f.AddRange(new[] { r.InternalName, r.UpTo, r.Reason });
        var list = entries.OrderBy(p => p.InternalName, StringComparer.Ordinal).ThenBy(p => p.Version, StringComparer.Ordinal)
            .ThenBy(p => p.Sha256, StringComparer.Ordinal).ToList();
        f.Add(list.Count.ToString(inv));
        foreach (var p in list)
        {
            f.AddRange(new[] { p.InternalName, p.Version, p.Sha256, p.Clients.Length.ToString(inv) });
            f.AddRange(p.Clients);
            var history = p.History ?? new List<PluginHistory>();
            f.AddRange(new[] { p.Released ?? "", history.Count.ToString(inv) });
            foreach (var x in history)
                f.AddRange(new[] { x.Version, x.Released, x.Changelog });
        }
        return PluginSignature.LengthPrefixed(f);
    }

    public static void SignList(PluginRepo repo, byte[] seed)
    {
        var h = repo.List ?? throw new InvalidOperationException("the list has no header");
        h.KeyId = PluginSignature.KeyId(Ed25519.PublicKey(seed));
        h.Signature = Convert.ToBase64String(Ed25519.Sign(seed, ListPayload(h, repo.Plugins)));
    }

    /// <summary>As CheckList, and the list must be of the given track.</summary>
    public static string? CheckList(PluginRepo repo, IReadOnlyList<string> trustedKeys, string? track) =>
        repo.List != null && repo.List.Track != track ? WrongTrack : CheckList(repo, trustedKeys);

    /// <summary>Null when the list has a well formed header signed by a trusted key over all its entries, else the reason.</summary>
    public static string? CheckList(PluginRepo repo, IReadOnlyList<string> trustedKeys)
    {
        var h = repo.List;
        if (h == null)
            return "the plugin list is not signed";
        if (h.Track is not (null or Testing or Updates))
            return "unknown list track";
        if (h.Serial < 1)
            return "invalid list serial";
        if (!ValidTime(h.Generated))
            return "invalid list time";
        if (h.Track == Updates && h.Revoked.Count > 0)
            return "the updates list cannot revoke";
        if (h.Revoked.Count > MaxRevoked || h.Revoked.Any(r => !ValidRevocation(r)))
            return "invalid revocation";
        if (repo.Plugins.Any(p => p.Clients.Length > MaxClients || p.Clients.Any(c => !ValidClient(c))))
            return "invalid client list";
        if (repo.Plugins.Any(p => !ValidDetails(p)))
            return "invalid release history";
        return PluginSignature.VerifySigned(h.KeyId, h.Signature, ListPayload(h, repo.Plugins), trustedKeys) is { } bad
            ? "plugin list: " + bad
            : null;
    }

    public static bool ValidDetails(SignedPlugin p) =>
        (string.IsNullOrEmpty(p.Released) || ValidDate(p.Released))
        && (p.History == null || (p.History.Count <= MaxHistory && p.History.All(h =>
            PluginSignature.ValidVersion(h.Version) && (h.Released.Length == 0 || ValidDate(h.Released)) && ValidHistoryLine(h.Changelog))));

    public static bool ValidRevocation(Revocation r) =>
        PluginSignature.ValidName(r.InternalName) && (r.UpTo == All || PluginSignature.ValidVersion(r.UpTo)) && ValidReason(r.Reason);

    // ---- overlay kill list ----

    public static byte[] SafetyPayload(SafetyList s)
    {
        var inv = CultureInfo.InvariantCulture;
        var f = new List<string> { SafetyDomain, s.Serial.ToString(inv), s.Generated, s.OverlayOffForClients.Count.ToString(inv) };
        foreach (var b in s.OverlayOffForClients)
            f.AddRange(new[] { b.Client, b.Reason });
        return PluginSignature.LengthPrefixed(f);
    }

    public static void Normalize(SafetyList s)
    {
        s.Generated ??= "";
        s.KeyId ??= "";
        s.Signature ??= "";
        s.OverlayOffForClients = (s.OverlayOffForClients ?? new List<ClientBlock>()).Where(b => b != null).ToList();
        foreach (var b in s.OverlayOffForClients)
        {
            b.Client ??= "";
            b.Reason ??= "";
        }
    }

    public static void SignSafety(SafetyList s, byte[] seed)
    {
        s.KeyId = PluginSignature.KeyId(Ed25519.PublicKey(seed));
        s.Signature = Convert.ToBase64String(Ed25519.Sign(seed, SafetyPayload(s)));
    }

    public static string? CheckSafety(SafetyList s, IReadOnlyList<string> trustedKeys)
    {
        if (s.Serial < 1)
            return "invalid serial";
        if (!ValidTime(s.Generated))
            return "invalid time";
        if (s.OverlayOffForClients.Count > MaxBlocks || s.OverlayOffForClients.Any(b => !ValidClient(b.Client) || !ValidReason(b.Reason)))
            return "invalid client entry";
        return PluginSignature.VerifySigned(s.KeyId, s.Signature, SafetyPayload(s), trustedKeys);
    }

    public static ClientBlock? OverlayOff(SafetyList? s, string version, Func<string> sha256) =>
        s?.OverlayOffForClients.FirstOrDefault(b => ClientMatches(new[] { b.Client }, version, sha256));

    // While any client is listed, a client whose version cannot be read is treated as listed.
    public static ClientBlock? OverlayOffFor(SafetyList? s, string version, Func<string> sha256)
    {
        if (s == null || s.OverlayOffForClients.Count == 0)
            return null;
        if (OverlayOff(s, version, sha256) is { } b)
            return b;
        return NormalizeClient(version).Length == 0 ? new ClientBlock { Client = "", Reason = UnknownClient } : null;
    }

    public static string PayloadHash(byte[] payload) => Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(payload));

    internal static void WriteAtomic(string path, byte[] bytes)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
        var tmp = path + "." + Guid.NewGuid().ToString("N")[..8] + ".tmp";
        File.WriteAllBytes(tmp, bytes);
        File.Move(tmp, path, overwrite: true);
    }
}

/// <summary>The newest verified plugin list header, kept on disk so revocations apply offline and older lists are refused.</summary>
internal sealed class ListStore
{
    private readonly string _path;
    private readonly IReadOnlyList<string> _keys;
    private readonly string? _track;

    public ListStore(string path, IReadOnlyList<string> keys, string? track = null)
    {
        _path = path;
        _keys = keys;
        _track = track;
    }

    public ListHeader? Header { get; private set; }
    // The whole accepted list; its Released and History are covered by the header's signature.
    public PluginRepo? Repo { get; private set; }
    private string _payloadHash = "";

    /// <summary>Reads the cached list. Null when it was loaded or there is none, else why it was ignored.</summary>
    public string? Load()
    {
        Header = null;
        Repo = null;
        if (_keys.Count == 0 || !File.Exists(_path))
            return null;
        try
        {
            var repo = SignedLists.ParseRepo(File.ReadAllBytes(_path));
            if (SignedLists.CheckList(repo, _keys, _track) is { } bad)
                return bad;
            Header = repo.List;
            Repo = repo;
            _payloadHash = SignedLists.PayloadHash(SignedLists.ListPayload(repo.List!, repo.Plugins));
            return null;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            return ex.Message;
        }
    }

    /// <summary>Takes a verified list unless it is older than the last one seen. Null when taken, else the reason.
    /// A cache that cannot be written is reported through saveError; the list is still taken.</summary>
    public string? Accept(PluginRepo verified, byte[] raw, out string? saveError)
    {
        saveError = null;
        var h = verified.List!;
        if (h.Track != _track)
            return SignedLists.WrongTrack;
        var hash = SignedLists.PayloadHash(SignedLists.ListPayload(h, verified.Plugins));
        if (Header != null && h.Serial < Header.Serial)
            return SignedLists.OlderList;
        if (Header != null && h.Serial == Header.Serial && hash != _payloadHash)
            return SignedLists.SameSerialDiffers;
        Header = h;
        Repo = verified;
        _payloadHash = hash;
        try
        {
            SignedLists.WriteAtomic(_path, raw);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            saveError = ex.Message;
        }
        return null;
    }
}

/// <summary>The newest verified overlay kill list, kept on disk so it applies offline.</summary>
internal sealed class SafetyStore
{
    private readonly string _path;
    private readonly IReadOnlyList<string> _keys;

    public SafetyStore(string path, IReadOnlyList<string> keys)
    {
        _path = path;
        _keys = keys;
    }

    public SafetyList? Current { get; private set; }

    public string? Load()
    {
        Current = null;
        if (_keys.Count == 0 || !File.Exists(_path))
            return null;
        try
        {
            var s = JsonSerializer.Deserialize<SafetyList>(File.ReadAllBytes(_path), PluginSignature.Json) ?? throw new JsonException("empty");
            SignedLists.Normalize(s);
            if (SignedLists.CheckSafety(s, _keys) is { } bad)
                return bad;
            Current = s;
            return null;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            return ex.Message;
        }
    }

    /// <summary>Null when the block was taken or brings nothing new (missing, same serial), else why it was refused.</summary>
    public string? Accept(SafetyList? s)
    {
        if (s == null)
            return null;
        SignedLists.Normalize(s);
        if (SignedLists.CheckSafety(s, _keys) is { } bad)
            return bad;
        if (Current != null && s.Serial < Current.Serial)
            return "older than the last one seen";
        if (Current != null && s.Serial == Current.Serial)
            return SignedLists.SafetyPayload(s).AsSpan().SequenceEqual(SignedLists.SafetyPayload(Current))
                ? null
                : "differs from the last one seen with the same serial";
        Current = s;
        try
        {
            SignedLists.WriteAtomic(_path, JsonSerializer.SerializeToUtf8Bytes(s, PluginSignature.Json));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return "kept for this session, not saved: " + ex.Message;
        }
        return null;
    }
}
