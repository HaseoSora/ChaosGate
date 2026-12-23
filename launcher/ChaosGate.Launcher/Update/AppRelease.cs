using System.Globalization;
using System.Security.Cryptography;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace ChaosGate;

internal sealed class AppFile
{
    public string Path { get; set; } = "";
    public long Size { get; set; }
    public string Sha256 { get; set; } = "";
}

/// <summary>A signed ChaosGate release (chaosgate-release.json).</summary>
internal sealed class AppRelease
{
    public int Format { get; set; } = AppReleases.Format;
    public string Version { get; set; } = "";
    public string MinVersion { get; set; } = "";
    public string Notes { get; set; } = "";
    public string DownloadUrl { get; set; } = "";
    public long Size { get; set; }
    public string Sha256 { get; set; } = "";
    public string TreeSha256 { get; set; } = "";
    public List<AppFile> Files { get; set; } = new();
    public string KeyId { get; set; } = "";
    public string Signature { get; set; } = "";
    // Signed on its own, so it can change without a new release; older ChaosGate versions ignore it.
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public SafetyList? Safety { get; set; }
    // "beta" for a test version on the rolling beta release, absent for a normal release; it selects the signing domain.
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Channel { get; set; }
}

// Signing and checking of ChaosGate releases. No launcher state, so the release tool and the tests share it.
internal static partial class AppReleases
{
    public const int Format = 1;
    public const long MaxManifestBytes = 1 << 20;
    public const long MaxZipBytes = 64L << 20;
    public const long MaxTreeBytes = 160L << 20;
    public const int MaxFiles = 512;
    public const int MaxNotes = 2000;
    public const string ManifestName = "chaosgate-release.json";
    public const string Beta = "beta";

    private const string Domain = "chaosgate-app-1";
    private const string BetaDomain = "chaosgate-app-beta-1";

    public static bool IsBeta(AppRelease r) => r.Channel == Beta;

    /// <summary>"0.8.7" for 0.8.7.0, "0.8.7.1" for a test version with a fourth part.</summary>
    public static string VersionText(Version? v) => v == null ? "0.0.0" : v.Revision > 0 ? v.ToString(4) : v.ToString(3);

    /// <summary>A test version downloads from the beta release only, and a normal release never from it.</summary>
    public static bool DownloadFitsChannel(AppRelease r) =>
        PluginSignature.TestAddress(r.DownloadUrl) || IsBeta(r) == PluginSignature.UnderTag(r.DownloadUrl, Beta);

    [GeneratedRegex(@"^[A-Za-z0-9][A-Za-z0-9_.\- ]{0,99}$")]
    private static partial Regex SegmentPattern();

    [GeneratedRegex(@"^(\d+(?:\.\d+){1,3}): ")]
    private static partial Regex NoteHead();

    [GeneratedRegex(@"^[0-9a-f]{64}$")]
    private static partial Regex HashPattern();

    [GeneratedRegex(@"^(con|prn|aux|nul|com\d|lpt\d)(\..*)?$", RegexOptions.IgnoreCase)]
    private static partial Regex DevicePattern();

    /// <summary>The notes by version, newest first as written. Lines without a "0.8.37: " head belong to the entry above,
    /// or to the release itself.</summary>
    public static List<(string Version, string Text)> NoteEntries(AppRelease r)
    {
        var list = new List<(string Version, string Text)>();
        foreach (var line in r.Notes.Replace("\r\n", "\n").Split('\n'))
        {
            var m = NoteHead().Match(line);
            if (m.Success)
                list.Add((m.Groups[1].Value, line[m.Length..]));
            else if (list.Count > 0)
                list[^1] = (list[^1].Version, list[^1].Text + "\n" + line);
            else if (line.Trim().Length > 0)
                list.Add((r.Version, line));
        }
        return list.Select(e => (e.Version, e.Text.Trim())).Where(e => e.Item2.Length > 0).ToList();
    }

    /// <summary>The notes for display, only those above a version when one is given.</summary>
    public static string NotesText(AppRelease r, string? above) =>
        string.Join("\n\n", NoteEntries(r).Where(e => above == null || Compare(e.Version, above) > 0)
            .Select(e => $"{e.Version}{(IsBeta(r) && e.Version == r.Version ? " (testing version)" : "")}\n{e.Text}"));

    /// <summary>This release's notes followed by the entries of an earlier one, whole entries up to MaxNotes.</summary>
    public static string WithHistory(AppRelease r, AppRelease earlier)
    {
        var own = NoteEntries(r);
        var text = string.Join("\n", own.Select(e => $"{e.Version}: {e.Text}"));
        foreach (var e in NoteEntries(earlier).Where(e => Compare(e.Version, r.Version) < 0 && own.All(o => Compare(o.Version, e.Version) != 0)))
        {
            var next = $"\n{e.Version}: {e.Text}";
            if (text.Length + next.Length > MaxNotes)
                break;
            text += next;
        }
        return text.TrimStart('\n');
    }

    // Relative, forward slashes, plain names, never inside data/ (settings, login, logs, plugin configs).
    public static bool ValidPath(string path)
    {
        if (path.Length == 0 || path.Length > 240)
            return false;
        var parts = path.Split('/');
        if (parts.Length > 6 || parts[0].Equals("data", StringComparison.OrdinalIgnoreCase))
            return false;
        return parts.All(s => SegmentPattern().IsMatch(s) && !s.EndsWith('.') && !s.EndsWith(' ') && !DevicePattern().IsMatch(s));
    }

    public static Version? ParseVersion(string v)
    {
        if (!PluginSignature.ValidVersion(v))
            return null;
        var n = v.Split('.').Select(x => int.Parse(x, CultureInfo.InvariantCulture)).Concat(new[] { 0, 0, 0 }).Take(4).ToArray();
        return new Version(n[0], n[1], n[2], n[3]);
    }

    /// <summary>Compares two dotted versions; "0.8" equals "0.8.0". Invalid versions sort first.</summary>
    public static int Compare(string a, string b)
    {
        var x = ParseVersion(a);
        var y = ParseVersion(b);
        if (x == null || y == null)
            return (x == null ? 0 : 1) - (y == null ? 0 : 1);
        return x.CompareTo(y);
    }

    public static byte[] Payload(AppRelease r)
    {
        var inv = CultureInfo.InvariantCulture;
        var fields = new List<string>
        {
            IsBeta(r) ? BetaDomain : Domain, r.Format.ToString(inv), r.Version, r.MinVersion, r.Size.ToString(inv), r.Sha256, r.TreeSha256, r.Notes,
            r.Files.Count.ToString(inv),
        };
        foreach (var f in r.Files)
        {
            fields.Add(f.Path);
            fields.Add(f.Size.ToString(inv));
            fields.Add(f.Sha256);
        }
        return PluginSignature.LengthPrefixed(fields);
    }

    public static string FilesTreeHash(IEnumerable<AppFile> files) =>
        PluginSignature.TreeHash(files.Select(f => (f.Path, f.Size, Convert.FromHexString(f.Sha256))));

    public static void Normalize(AppRelease r)
    {
        r.Version ??= "";
        r.MinVersion ??= "";
        r.Notes ??= "";
        r.DownloadUrl ??= "";
        r.Sha256 ??= "";
        r.TreeSha256 ??= "";
        r.KeyId ??= "";
        r.Signature ??= "";
        if (r.Channel == "")
            r.Channel = null;
        r.Files = (r.Files ?? new List<AppFile>()).Where(f => f != null).ToList();
        foreach (var f in r.Files)
        {
            f.Path ??= "";
            f.Sha256 ??= "";
        }
    }

    public static AppRelease Parse(byte[] json)
    {
        var r = JsonSerializer.Deserialize<AppRelease>(json, PluginSignature.Json) ?? throw new JsonException("empty");
        Normalize(r);
        return r;
    }

    public static string Serialize(AppRelease r) => JsonSerializer.Serialize(r, PluginSignature.Json) + "\n";

    public static void Sign(AppRelease r, byte[] seed)
    {
        var pub = Ed25519.PublicKey(seed);
        r.KeyId = PluginSignature.KeyId(pub);
        r.Signature = Convert.ToBase64String(Ed25519.Sign(seed, Payload(r)));
    }

    /// <summary>Null when the release is well formed and signed by one of the trusted keys, else the reason.</summary>
    public static string? Check(AppRelease r, IReadOnlyList<string> trustedKeys)
    {
        if (r.Format != Format)
            return "unknown release format";
        if (r.Channel is not (null or Beta))
            return "unknown release channel";
        if (!PluginSignature.ValidVersion(r.Version))
            return "invalid version";
        if (r.MinVersion.Length > 0 && !PluginSignature.ValidVersion(r.MinVersion))
            return "invalid minimum version";
        if (!HashPattern().IsMatch(r.Sha256) || !HashPattern().IsMatch(r.TreeSha256))
            return "invalid hash";
        if (r.Size <= 0 || r.Size > MaxZipBytes)
            return "invalid size";
        if (r.Notes.Length > MaxNotes)
            return "notes are too long";
        if (r.Files.Count == 0 || r.Files.Count > MaxFiles)
            return "invalid file list";
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        long total = 0;
        foreach (var f in r.Files)
        {
            if (!ValidPath(f.Path) || !seen.Add(f.Path))
                return "invalid file path: " + f.Path;
            if (f.Size < 0 || !HashPattern().IsMatch(f.Sha256))
                return "invalid file entry: " + f.Path;
            total += f.Size;
        }
        if (total > MaxTreeBytes)
            return "release is too large when unpacked";
        if (!seen.Contains("ChaosGate.exe") || !seen.Contains("ChaosGate.dll") || !seen.Contains("ChaosGate.runtimeconfig.json") || !seen.Contains("ChaosGate.deps.json"))
            return "the release is missing ChaosGate.exe or its runtime files";
        // Directory prefixes must not collide with file names.
        foreach (var f in r.Files)
        {
            var parts = f.Path.Split('/');
            for (var i = 1; i < parts.Length; i++)
                if (seen.Contains(string.Join('/', parts.Take(i))))
                    return "invalid file path: " + f.Path;
        }
        if (FilesTreeHash(r.Files) != r.TreeSha256)
            return "file list does not match its hash";
        return PluginSignature.VerifySigned(r.KeyId, r.Signature, Payload(r), trustedKeys);
    }

    /// <summary>Checks a downloaded package against its signed release and unpacks it into dest.
    /// Null on success, else the reason; dest is removed on failure.</summary>
    public static string? ExtractChecked(string zipPath, AppRelease r, string dest)
    {
        if (PluginSignature.ExtractZip(zipPath, r.Size, r.Sha256, dest, MaxFiles, MaxTreeBytes) is { } bad)
            return bad;
        try
        {
            if (PluginSignature.TreeHash(dest) != r.TreeSha256)
                return PluginSignature.Fail(dest, "unpacked files do not match the signed file list");
            return null;
        }
        catch (Exception ex)
        {
            return PluginSignature.Fail(dest, "package could not be read: " + ex.Message);
        }
    }

    public static AppFile Describe(string root, string rel)
    {
        using var s = File.OpenRead(Path.Combine(root, rel));
        return new AppFile { Path = rel, Size = s.Length, Sha256 = Convert.ToHexString(SHA256.HashData(s)).ToLowerInvariant() };
    }
}
