using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;

namespace ChaosGate;

/// <summary>One plugin in a remote plugin list (pluginmaster.json).</summary>
internal sealed class SignedPlugin
{
    public string InternalName { get; set; } = "";
    public string Name { get; set; } = "";
    public string Author { get; set; } = "";
    public string Version { get; set; } = "";
    public int ApiLevel { get; set; }
    public string Description { get; set; } = "";
    public string Changelog { get; set; } = "";
    public string[] Tags { get; set; } = Array.Empty<string>();
    public string DownloadUrl { get; set; } = "";
    public long Size { get; set; }
    public string Sha256 { get; set; } = "";
    public string TreeSha256 { get; set; } = "";
    // Covered by the list header's signature, not by Signature; plugin.json carries the same list.
    public string[] Clients { get; set; } = Array.Empty<string>();
    public string KeyId { get; set; } = "";
    public string Signature { get; set; } = "";
    // Released and History are covered by the list header's signature only, so an older ChaosGate still verifies the entry.
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Released { get; set; }
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public List<PluginHistory>? History { get; set; }
    // The list the entry belongs to; set from the list header when a list is read, kept in origin records. Picks the signing domain.
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Track { get; set; }
}

/// <summary>An earlier version of a plugin, as kept in the list.</summary>
internal sealed class PluginHistory
{
    public string Version { get; set; } = "";
    public string Released { get; set; } = "";
    public string Changelog { get; set; } = "";
}

internal sealed class PluginRepo
{
    public int Format { get; set; } = 1;
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public ListHeader? List { get; set; }
    public List<SignedPlugin> Plugins { get; set; } = new();
}

// Signing and checking of remote plugins. No framework state, so the release tool and the tests share it.
internal static partial class PluginSignature
{
    public const long MaxRepoBytes = 1 << 20;
    public const long MaxZipBytes = 32L << 20;
    public const long MaxTreeBytes = 64L << 20;
    public const int MaxFiles = 256;

    private const string Domain = "chaosgate-plugin-1";
    // Testing entries have their own domain, so one cannot be moved into the main list or back.
    private const string TestingDomain = "chaosgate-plugin-testing-1";
    private const string UpdatesDomain = "chaosgate-plugin-updates-1";

    // Releases of these two repositories are the only start addresses; the asset hosts are allowed only as redirect targets.
    public const string RepoHome = "github.com/dotChaosGate/ChaosGate/";
    public const string ReleaseHome = RepoHome + "releases/";
    public const string PluginRepoHome = "github.com/dotChaosGate/plugins/";
    public const string PluginReleaseHome = PluginRepoHome + "releases/";

    public static readonly string[] AssetHosts = { "objects.githubusercontent.com", "release-assets.githubusercontent.com" };

    public static readonly JsonSerializerOptions Json = new()
    {
        WriteIndented = true,
        PropertyNameCaseInsensitive = true,
        ReadCommentHandling = JsonCommentHandling.Skip,
        AllowTrailingCommas = true,
    };

    [GeneratedRegex(@"^[A-Za-z0-9][A-Za-z0-9_.\-]{0,63}$")]
    private static partial Regex NamePattern();

    [GeneratedRegex(@"^[0-9]{1,9}(\.[0-9]{1,9}){1,3}$")]
    private static partial Regex VersionPattern();

    [GeneratedRegex(@"^[0-9a-f]{64}$")]
    private static partial Regex HashPattern();

    // Used as a folder name, so no separators, no "..", no device names, no install staging suffix.
    public static bool ValidName(string name) =>
        NamePattern().IsMatch(name) && !name.EndsWith('.') && !name.Contains("..")
        && !name.EndsWith(".new", StringComparison.OrdinalIgnoreCase) && !name.EndsWith(".old", StringComparison.OrdinalIgnoreCase)
        && !Regex.IsMatch(name, @"^(con|prn|aux|nul|com\d|lpt\d)(\..*)?$", RegexOptions.IgnoreCase);

    public static bool ValidVersion(string v) => VersionPattern().IsMatch(v);

    public static bool AllowedUrl(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) && AllowedUrl(u);

    /// <summary>A start address: https on github.com under the releases of the ChaosGate or the plugins repository.</summary>
    public static bool AllowedUrl(Uri u) => UnderHome(u, ReleaseHome) || UnderHome(u, PluginReleaseHome);

    /// <summary>A ChaosGate release address (launcher updates).</summary>
    public static bool AppUrl(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) && UnderHome(u, ReleaseHome);

    /// <summary>A plugins repository release address (plugin lists and downloads).</summary>
    public static bool PluginUrl(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) && UnderHome(u, PluginReleaseHome);

    /// <summary>A saved plugin list address, or fallback when it is not a plugins repository address (older versions saved the old home).</summary>
    public static string SavedPluginListUrl(string? saved, string fallback) =>
        !string.IsNullOrEmpty(saved) && PluginUrl(saved) ? saved : fallback;

    private static bool UnderHome(Uri u, string home)
    {
#if CHAOSGATE_TEST
        if (TestAuthority(u))
            return true;
#endif
        if (!PlainHttps(u) || !u.IdnHost.Equals("github.com", StringComparison.OrdinalIgnoreCase))
            return false;
        var path = u.AbsolutePath;
        var prefix = home[home.IndexOf('/')..];
        if (!path.StartsWith(prefix, StringComparison.OrdinalIgnoreCase) || path.Length == prefix.Length)
            return false;
        // Uri folds plain dot segments; escaped or empty segments could still be read differently by a server.
        return !path.Contains("//", StringComparison.Ordinal) && !path.Contains('%') && !path.Contains('\\')
               && !path.Split('/').Any(seg => seg is "." or "..");
    }

    /// <summary>A redirect hop: a start address, or a GitHub asset host.</summary>
    public static bool AllowedHop(Uri u) =>
        AllowedUrl(u) || (PlainHttps(u) && AssetHosts.Contains(u.IdnHost, StringComparer.OrdinalIgnoreCase));

    /// <summary>True when u is a start address under releases/download/tag/ of the ChaosGate repository. No test seam.</summary>
    public static bool UnderTag(Uri u, string tag)
    {
        var prefix = ReleaseHome[ReleaseHome.IndexOf('/')..] + "download/" + tag + "/";
        return UnderHome(u, ReleaseHome) && u.AbsolutePath.StartsWith(prefix, StringComparison.OrdinalIgnoreCase) && u.AbsolutePath.Length > prefix.Length;
    }

    public static bool UnderTag(string url, string tag) => Uri.TryCreate(url, UriKind.Absolute, out var u) && UnderTag(u, tag);

    /// <summary>The local test server address; always false outside test builds.</summary>
    public static bool TestAddress(string url)
    {
#if CHAOSGATE_TEST
        return Uri.TryCreate(url, UriKind.Absolute, out var u) && TestAuthority(u);
#else
        return false;
#endif
    }

    /// <summary>A third-party repository or download address: https on the default port, any host, no user info.</summary>
    // A trailing dot names the same host to HttpClient but slips past host comparisons.
    public static bool ThirdPartyUrl(Uri u) => PlainHttps(u) && u.IdnHost.Length > 0 && !u.IdnHost.EndsWith('.');

    public static bool ThirdPartyUrl(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) && ThirdPartyUrl(u);

    private static bool PlainHttps(Uri u) => u.Scheme == Uri.UriSchemeHttps && u.IsDefaultPort && u.UserInfo.Length == 0;

#if CHAOSGATE_TEST
    private static bool TestAuthority(Uri u) =>
        Environment.GetEnvironmentVariable("CHAOSGATE_TEST_REMOTE") is { Length: > 0 } test && u.GetLeftPart(UriPartial.Authority) == test;
#endif

    /// <summary>Why this build never contacts the plugin source, or null when it may.</summary>
    public static string? RemoteOffReason(bool publicBuild, int keyCount) =>
        !publicBuild ? "Local build: updates from GitHub are off."
        : keyCount == 0 ? "This ChaosGate build has no official key."
        : null;

    public static string KeyId(byte[] publicKey) => Convert.ToHexString(SHA256.HashData(publicKey).AsSpan(0, 8)).ToLowerInvariant();

    // Every field and every tag length-prefixed, tags after their count, so no field can spill into the next.
    public static byte[] Payload(SignedPlugin p)
    {
        var inv = System.Globalization.CultureInfo.InvariantCulture;
        return LengthPrefixed(new[]
        {
            p.Track switch { SignedLists.Testing => TestingDomain, SignedLists.Updates => UpdatesDomain, _ => Domain }, p.InternalName, p.Name, p.Author, p.Version, p.ApiLevel.ToString(inv),
            p.Size.ToString(inv), p.Sha256, p.TreeSha256, p.Description, p.Changelog, p.Tags.Length.ToString(inv),
        }.Concat(p.Tags));
    }

    public static byte[] LengthPrefixed(IEnumerable<string> fields)
    {
        using var ms = new MemoryStream();
        Span<byte> len = stackalloc byte[4];
        foreach (var f in fields)
        {
            var b = Encoding.UTF8.GetBytes(f);
            System.Buffers.Binary.BinaryPrimitives.WriteInt32LittleEndian(len, b.Length);
            ms.Write(len);
            ms.Write(b);
        }
        return ms.ToArray();
    }

    // JSON null leaves a property null; the rest of the code expects empty values.
    public static void Normalize(SignedPlugin p)
    {
        p.InternalName ??= "";
        p.Name ??= "";
        p.Author ??= "";
        p.Version ??= "";
        p.Description ??= "";
        p.Changelog ??= "";
        p.Tags = (p.Tags ?? Array.Empty<string>()).Where(t => t != null).ToArray();
        p.Clients = (p.Clients ?? Array.Empty<string>()).Where(c => c != null).ToArray();
        p.DownloadUrl ??= "";
        p.Sha256 ??= "";
        p.TreeSha256 ??= "";
        p.KeyId ??= "";
        p.Signature ??= "";
        if (p.History != null)
        {
            p.History = p.History.Where(h => h != null).ToList();
            foreach (var h in p.History)
            {
                h.Version ??= "";
                h.Released ??= "";
                h.Changelog ??= "";
            }
        }
    }

    public static void Sign(SignedPlugin p, byte[] seed)
    {
        var pub = Ed25519.PublicKey(seed);
        p.KeyId = KeyId(pub);
        p.Signature = Convert.ToBase64String(Ed25519.Sign(seed, Payload(p)));
    }

    /// <summary>Null when the entry is well formed and signed by one of the trusted keys, else the reason.</summary>
    public static string? Check(SignedPlugin p, IReadOnlyList<string> trustedKeys)
    {
        if (!ValidName(p.InternalName))
            return "invalid plugin name";
        if (!ValidVersion(p.Version))
            return "invalid version";
        if (!HashPattern().IsMatch(p.Sha256) || !HashPattern().IsMatch(p.TreeSha256))
            return "invalid hash";
        if (p.Size <= 0 || p.Size > MaxZipBytes)
            return "invalid size";
        return VerifySigned(p.KeyId, p.Signature, Payload(p), trustedKeys);
    }

    /// <summary>Null when signature is a valid Ed25519 signature of payload by the trusted key named keyId, else the reason.</summary>
    public static string? VerifySigned(string keyId, string signature, byte[] payload, IReadOnlyList<string> trustedKeys)
    {
        if (signature.Length == 0)
            return "not signed";
        byte[] sig;
        try { sig = Convert.FromBase64String(signature); }
        catch (FormatException) { return "signature is not valid base64"; }
        foreach (var k in trustedKeys)
        {
            byte[] pub;
            try { pub = Convert.FromBase64String(k); }
            catch (FormatException) { continue; }
            if (pub.Length != 32 || !KeyId(pub).Equals(keyId, StringComparison.OrdinalIgnoreCase))
                continue;
            return Ed25519.Verify(pub, payload, sig) ? null : "signature does not match";
        }
        return "signed by an unknown key";
    }

    public static string FileSha256(string path)
    {
        using var f = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(f)).ToLowerInvariant();
    }

    /// <summary>Files under dir, hidden ones included. Linked subfolders (junctions, symbolic links) are skipped, so a link loop cannot recurse.</summary>
    public static IEnumerable<FileInfo> TreeFiles(string dir)
    {
        var dirs = new Stack<DirectoryInfo>();
        dirs.Push(new DirectoryInfo(dir));
        while (dirs.Count > 0)
        {
            var d = dirs.Pop();
            foreach (var i in d.EnumerateFileSystemInfos())
                if (i is FileInfo f)
                    yield return f;
                else if ((i.Attributes & FileAttributes.ReparsePoint) == 0)
                    dirs.Push((DirectoryInfo)i);
        }
    }

    /// <summary>Hash over every file under dir: relative path, size and content hash, in ordinal path order.</summary>
    public static string TreeHash(string dir)
    {
        var root = Path.GetFullPath(dir);
        var files = TreeFiles(root).Select(fi => fi.FullName)
            .Select(f =>
            {
                using var s = File.OpenRead(f);
                return (Path.GetRelativePath(root, f).Replace('\\', '/'), s.Length, SHA256.HashData(s));
            })
            .ToList();
        return TreeHash(files);
    }

    /// <summary>The same hash from a file list: path with forward slashes, size, SHA-256 of the content.</summary>
    public static string TreeHash(IEnumerable<(string Path, long Size, byte[] Sha256)> files)
    {
        using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        Span<byte> num = stackalloc byte[8];
        foreach (var (rel, size, hash) in files.OrderBy(f => f.Path, StringComparer.Ordinal))
        {
            var name = Encoding.UTF8.GetBytes(rel);
            System.Buffers.Binary.BinaryPrimitives.WriteInt32LittleEndian(num, name.Length);
            sha.AppendData(num[..4]);
            sha.AppendData(name);
            System.Buffers.Binary.BinaryPrimitives.WriteInt64LittleEndian(num, size);
            sha.AppendData(num);
            sha.AppendData(hash);
        }
        return Convert.ToHexString(sha.GetHashAndReset()).ToLowerInvariant();
    }

    /// <summary>Checks a downloaded zip against its signed entry and extracts it into dest (which must not exist).
    /// Null on success, else the reason; dest is removed on failure.</summary>
    public static string? ExtractChecked(string zipPath, SignedPlugin p, string dest)
    {
        if (ExtractZip(zipPath, p.Size, p.Sha256, dest, MaxFiles, MaxTreeBytes) is { } bad)
            return bad;
        try
        {
            if (TreeHash(dest) != p.TreeSha256)
                return Fail(dest, "unpacked files do not match the signed file list");
            if (CheckManifest(dest, p) is { } wrong)
                return Fail(dest, wrong);
            if (p.Track == SignedLists.Updates && ManifestName(dest) != p.Name)
                return Fail(dest, "plugin.json has another name than the list");
            return null;
        }
        catch (Exception ex)
        {
            return Fail(dest, "package could not be read: " + ex.Message);
        }
    }

    /// <summary>Checks size and SHA-256 of a zip, then unpacks it into dest with path, count and size limits.
    /// Null on success, else the reason; dest is removed on failure.</summary>
    public static string? ExtractZip(string zipPath, long signedSize, string signedSha256, string dest, int maxFiles, long maxBytes)
    {
        try
        {
            var size = new FileInfo(zipPath).Length;
            if (size != signedSize)
                return $"download size {size} does not match the signed size {signedSize}";
            if (FileSha256(zipPath) != signedSha256)
                return "download hash does not match the signed hash";
            if (Directory.Exists(dest))
                Directory.Delete(dest, true);
            var root = Path.GetFullPath(dest) + Path.DirectorySeparatorChar;
            Directory.CreateDirectory(root);
            using (var zip = ZipFile.OpenRead(zipPath))
            {
                if (zip.Entries.Count > maxFiles)
                    return Fail(dest, "too many files in the package");
                long total = 0;
                var buf = new byte[81920];
                foreach (var entry in zip.Entries)
                {
                    var name = entry.FullName.Replace('\\', '/');
                    if (name.EndsWith('/'))
                        continue;
                    if (name.StartsWith('/') || name.Contains(':') || name.Split('/').Any(s => s is "" or "." or ".."))
                        return Fail(dest, "unsafe path in the package: " + name);
                    var target = Path.GetFullPath(Path.Combine(root, name));
                    if (!target.StartsWith(root, StringComparison.OrdinalIgnoreCase) || File.Exists(target))
                        return Fail(dest, "unsafe path in the package: " + name);
                    Directory.CreateDirectory(Path.GetDirectoryName(target)!);
                    var tooBig = false;
                    using (var src = entry.Open())
                    using (var dst = new FileStream(target, FileMode.CreateNew, FileAccess.Write))
                    {
                        int n;
                        while ((n = src.Read(buf, 0, buf.Length)) > 0)
                        {
                            total += n;
                            if (total > maxBytes)
                            {
                                tooBig = true;
                                break;
                            }
                            dst.Write(buf, 0, n);
                        }
                    }
                    if (tooBig)
                        return Fail(dest, "package is too large when unpacked");
                }
            }
            return null;
        }
        catch (Exception ex)
        {
            return Fail(dest, "package could not be read: " + ex.Message);
        }
    }

    // The plugin.json inside must name the same plugin, version, author and API level the signature covers.
    public static string? CheckManifest(string dir, SignedPlugin p, Func<string, string>? cleanAuthor = null)
    {
        var path = Path.Combine(dir, "plugin.json");
        if (!File.Exists(path))
            return "plugin.json is missing";
        using var doc = JsonDocument.Parse(File.ReadAllText(path), new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
        string Str(string key) => Prop(doc.RootElement, key) is { ValueKind: JsonValueKind.String } v ? v.GetString() ?? "" : "";
        var level = Prop(doc.RootElement, "ApiLevel") is { ValueKind: JsonValueKind.Number } l && l.TryGetInt32(out var lv) ? lv : 1;
        if (Str("InternalName") != p.InternalName || Str("Version") != p.Version || (cleanAuthor?.Invoke(Str("Author")) ?? Str("Author")) != p.Author || level != p.ApiLevel)
            return "plugin.json does not match the signed entry";
        var clients = Prop(doc.RootElement, "Clients") is { ValueKind: JsonValueKind.Array } arr
            ? arr.EnumerateArray().Select(c => c.ValueKind == JsonValueKind.String ? c.GetString() ?? "" : "?").ToArray()
            : Array.Empty<string>();
        if (!SameClients(clients, p.Clients))
            return "plugin.json does not match the signed entry";
        var asm = Str("Assembly");
        if (asm.Length == 0 || asm.IndexOfAny(new[] { '/', '\\', ':' }) >= 0 || !File.Exists(Path.Combine(dir, asm)))
            return "the plugin assembly is missing";
        return null;
    }

    public static bool SameClients(IEnumerable<string> a, IEnumerable<string> b) =>
        a.Select(SignedLists.NormalizeClient).Order(StringComparer.Ordinal).SequenceEqual(b.Select(SignedLists.NormalizeClient).Order(StringComparer.Ordinal));

    /// <summary>The Name in plugin.json, "" when absent; null when it is not a string or any top-level key repeats in any case.</summary>
    // CheckManifest reads the first of repeated keys and the plugin loader the last, so a repeat could install under another name.
    public static string? ManifestName(string dir)
    {
        using var doc = JsonDocument.Parse(File.ReadAllText(Path.Combine(dir, "plugin.json")), new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
        if (doc.RootElement.ValueKind != JsonValueKind.Object)
            return null;
        var props = doc.RootElement.EnumerateObject().ToList();
        if (props.Select(p => p.Name).Distinct(StringComparer.OrdinalIgnoreCase).Count() != props.Count)
            return null;
        return Prop(doc.RootElement, "Name") is not { } v ? "" : v.ValueKind == JsonValueKind.String ? v.GetString() : null;
    }

    private static JsonElement? Prop(JsonElement obj, string name)
    {
        if (obj.ValueKind != JsonValueKind.Object)
            return null;
        foreach (var p in obj.EnumerateObject())
            if (p.Name.Equals(name, StringComparison.OrdinalIgnoreCase))
                return p.Value;
        return null;
    }

    public static string Fail(string dest, string reason)
    {
        try
        {
            if (Directory.Exists(dest))
                Directory.Delete(dest, true);
        }
        catch (IOException)
        {
        }
        catch (UnauthorizedAccessException)
        {
        }
        return reason;
    }
}
