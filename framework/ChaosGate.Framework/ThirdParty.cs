using System.Buffers;
using System.Globalization;
using System.Text;
using System.Text.Json;

namespace ChaosGate;

/// <summary>The repository a third-party plugin was installed from, kept so it updates only from there.</summary>
internal sealed class ThirdPartyOrigin
{
    public string InternalName { get; set; } = "";
    public string Version { get; set; } = "";
    public string RepoUrl { get; set; } = "";
    public string TreeSha256 { get; set; } = "";
}

/// <summary>One fetched third-party list: its usable entries by name, or why it could not be read.</summary>
internal sealed record ThirdPartyList(string Url, Dictionary<string, SignedPlugin>? Plugins, string? Error, int Refused = 0);

// Plugin lists hosted by plugin authors: the official list shape without signatures. Only integrity is checked.
internal static class ThirdParty
{
    public const int MaxRepos = 10, MaxPlugins = 200, MaxUrl = 400;
    public const string LabelPrefix = "Third-party: ";
    public const string Warning = "Plugins from third-party repositories are not checked by ChaosGate. Their authors are responsible for them.";
    public const string RemoveNote = "Plugins installed from it stay, without updates.";

    /// <summary>The stored form of a repository address, or null and the reason.</summary>
    public static string? NormalizeUrl(string input, out string? problem)
    {
        problem = null;
        var t = input.Trim();
        if (t.Length == 0 || t.Length > MaxUrl || !Uri.TryCreate(t, UriKind.Absolute, out var u))
            problem = "Not a valid address.";
        else if (u.Scheme != Uri.UriSchemeHttps)
            problem = "Only https:// addresses can be added.";
        else if (u.IdnHost.EndsWith('.'))
            problem = "Remove the dot at the end of the host name.";
        else if (!PluginSignature.ThirdPartyUrl(u))
            problem = "Use an https:// address without a port or user name.";
        else if (OfficialLooking(u))
            problem = "This address belongs to ChaosGate.";
        else
            return u.AbsoluteUri;
        return null;
    }

    // The ChaosGate organisation and its Pages site never host a third-party list.
    public static bool OfficialLooking(Uri u)
    {
        var host = u.IdnHost.ToLowerInvariant();
        if (host == "dotchaosgate.github.io")
            return true;
        if (host is not ("github.com" or "www.github.com" or "raw.githubusercontent.com"))
            return false;
        // GitHub names never hold an escape, so any one is treated as hiding the organisation.
        var first = u.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries).FirstOrDefault() ?? "";
        return first.Contains('%') || Clip(Uri.UnescapeDataString(first), MaxUrl, lines: false).Equals("dotChaosGate", StringComparison.OrdinalIgnoreCase);
    }

    public static bool SameUrl(string? a, string? b) => a != null && b != null && string.Equals(a, b, StringComparison.Ordinal);

    /// <summary>The host, plus the first folder when the path has more than one part.</summary>
    public static string RepoName(string url)
    {
        if (!Uri.TryCreate(url, UriKind.Absolute, out var u))
            return "unknown";
        var parts = u.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries);
        return Clip(parts.Length >= 2 ? u.IdnHost + "/" + Uri.UnescapeDataString(parts[0]) : u.IdnHost, 48, lines: false);
    }

    public static string HostOf(string url) => Uri.TryCreate(url, UriKind.Absolute, out var u) ? u.IdnHost : "unknown";

    /// <summary>Null when the entry can be listed: valid name and version, a https download, its size and SHA-256.</summary>
    public static string? CheckEntry(SignedPlugin p) =>
        !PluginSignature.ValidName(p.InternalName) ? "invalid plugin name"
        : !PluginSignature.ValidVersion(p.Version) ? "invalid version"
        : !IsHash(p.Sha256) ? "invalid hash"
        : p.Size <= 0 || p.Size > PluginSignature.MaxZipBytes ? "invalid size"
        : !PluginSignature.ThirdPartyUrl(p.DownloadUrl) ? "the download address is not https"
        : p.Clients.Length > SignedLists.MaxClients || p.Clients.Any(c => !SignedLists.ValidClient(c)) ? "invalid client"
        : null;

    /// <summary>Why the entry may not be installed, or null. Official names, official display names and revoked versions are refused.</summary>
    public static string? Refusal(SignedPlugin p, Func<string, bool> officialName, Func<string, bool> officialDisplayName,
        Func<string, string, Revocation?> revoked) =>
        CheckEntry(p)
        ?? NameTaken(p.InternalName, DisplayName(p), officialName, officialDisplayName)
        ?? (revoked(p.InternalName, p.Version) != null ? $"version {p.Version} was revoked" : null);

    /// <summary>Why a third-party plugin's names clash with an official plugin, or null. Install refusal and the conflict hold both use it.</summary>
    public static string? NameTaken(string internalName, string displayName, Func<string, bool> officialName, Func<string, bool> officialDisplayName) =>
        officialName(internalName) ? "an official plugin has this name"
        : officialDisplayName(internalName) ? "an official plugin has a name like this"
        : officialDisplayName(displayName) ? "an official plugin has this display name"
        : null;

    public static string DisplayName(SignedPlugin p) => p.Name.Length > 0 ? p.Name : p.InternalName;

    // Small capitals, kra and turned w are prototypes in confusables.txt but read as the Latin letter in another case.
    private const string SmallForm = "\u1D00\u0299\u1D05\u1D07\uA730\u0262\u029C\u1D0A\u0138\u029F\u028D\u0274\u1D18\uA7AF\u0280\u1D1B";
    private const string SmallLatin = "abdefghjklmnpqrt";

    public enum Look { AsWritten, Lower, Upper }

    /// <summary>True when two display names share a comparison key.</summary>
    public static bool LookAlike(string a, string b)
    {
        var x = Keys(a);
        var y = Keys(b);
        for (var i = 0; i < x.Length; i++)
            if (x[i] == y[i])
                return true;
        return false;
    }

    /// <summary>The Fold forms of a display name in each Look, tagged so one set can hold the keys of many names.</summary>
    public static string[] Keys(string s)
    {
        if (KeyCache.TryGetValue(s, out var known))
            return known;
        if (KeyCache.Count >= 4096)
            KeyCache.Clear();
        return KeyCache[s] = new[] { "=" + Fold(s, Look.AsWritten), "l" + Fold(s, Look.Lower), "u" + Fold(s, Look.Upper) };
    }

    // 15 to 50 us a name uncached; Rescan takes the keys of every official name again.
    private static readonly System.Collections.Concurrent.ConcurrentDictionary<string, string[]> KeyCache = new(StringComparer.Ordinal);

    /// <summary>A UTS #39 skeleton taken before and after NFKC, without format characters, blank letters, line separators,
    /// spaces narrower than a thin space or uncomposed marks, and with single spaces. Lower and Upper case the name first,
    /// so l, I, 1 and | are one letter as written, i and I lowered, and I, 1, | and an l among capitals raised.</summary>
    public static string Fold(string s, Look how)
    {
        var t = Strip(s);
        // NFKC alone turns lunate sigma into a Greek sigma, so the skeleton also runs before it.
        if (how == Look.AsWritten)
            return Skeleton(Normalize(Skeleton(t), NormalizationForm.FormKC));
        if (how == Look.Lower)
        {
            t = Skeleton(Normalize(Skeleton(Case(t, false)), NormalizationForm.FormKC));
            return Case(Skeleton(Case(t, false)), false);
        }
        t = Skeleton(Normalize(Skeleton(Case(CapitalL(t), true), raise: true), NormalizationForm.FormKC), raise: true);
        return Skeleton(Case(t, true), raise: true);
    }

    // A run of ASCII l beside a capital and no small letter is drawn about as tall as I in Segoe UI.
    // A run that is a whole word is judged by the words around it.
    private static string CapitalL(string s)
    {
        if (!s.Contains('l'))
            return s;
        var c = s.ToCharArray();
        for (var i = 0; i < s.Length;)
        {
            if (s[i] != 'l')
            {
                i++;
                continue;
            }
            var end = i;
            while (end < s.Length && s[end] == 'l')
                end++;
            var before = Before(s, i);
            var after = After(s, end);
            if (before.Value == ' ' && after.Value == ' ')
            {
                before = i > 0 ? Before(s, i - 1) : before;
                after = end < s.Length ? After(s, end + 1) : after;
            }
            if ((Capital(before) || Capital(after)) && !Rune.IsLower(before) && !Rune.IsLower(after))
                c.AsSpan(i, end - i).Fill('I');
            i = end;
        }
        return new string(c);
    }

    private static Rune Before(string s, int i) =>
        i > 0 && Rune.DecodeLastFromUtf16(s.AsSpan(0, i), out var r, out _) == OperationStatus.Done ? r : new Rune(' ');

    private static Rune After(string s, int i) =>
        i < s.Length && Rune.DecodeFromUtf16(s.AsSpan(i), out var r, out _) == OperationStatus.Done ? r : new Rune(' ');

    // Mathematical capitals are left out: Segoe UI has no glyph for them.
    private static bool Capital(Rune r) =>
        r.Value is < 0x1D400 or > 0x1D7FF
        && (Rune.GetUnicodeCategory(r) == UnicodeCategory.UppercaseLetter || Confusables.TryMap(r.Value, out var p) && p.Length > 0 && p[0] is >= 'A' and <= 'Z');

    private static string Strip(string s)
    {
        var sb = new StringBuilder(s.Length);
        var space = false;
        foreach (var r in Normalize(s, NormalizationForm.FormC).EnumerateRunes())
        {
            var cat = Rune.GetUnicodeCategory(r);
            // Zero or under a thin space wide in Segoe UI.
            if (cat is UnicodeCategory.NonSpacingMark or UnicodeCategory.EnclosingMark or UnicodeCategory.Format
                    or UnicodeCategory.LineSeparator or UnicodeCategory.ParagraphSeparator || Rune.IsControl(r)
                || r.Value is 0x115F or 0x1160 or 0x3164 or 0xFFA0 or 0x2800 or 0x2006 or 0x200A or 0x202F)
                continue;
            if (cat == UnicodeCategory.SpaceSeparator || Rune.IsWhiteSpace(r))
            {
                space = sb.Length > 0;
                continue;
            }
            if (space)
                sb.Append(' ');
            space = false;
            sb.Append(r.ToString());
        }
        return sb.ToString();
    }

    private static string Normalize(string s, NormalizationForm form)
    {
        try { return s.Normalize(form); }
        catch (ArgumentException) { return s; }
    }

    // UTS #39 skeleton: NFD, every code point to its prototype, NFD again.
    // With raise, a small letter without a capital (script l, math small l) maps to its prototype raised,
    // and anything else whose prototype is l (I, 1, |) to I, so later raising keeps the two apart.
    private static string Skeleton(string s, bool raise = false)
    {
        var sb = new StringBuilder(s.Length + 8);
        foreach (var r in Normalize(s, NormalizationForm.FormD).EnumerateRunes())
            if (!Confusables.TryMap(r.Value, out var proto))
                sb.Append(r.ToString());
            else if (raise && Rune.GetUnicodeCategory(r) is UnicodeCategory.LowercaseLetter or UnicodeCategory.ModifierLetter)
                sb.Append(proto.ToString().ToUpperInvariant());
            else if (raise)
                sb.Append(proto.ToString().Replace('l', 'I'));
            else
                sb.Append(proto);
        return Normalize(sb.ToString(), NormalizationForm.FormD);
    }

    private static string Case(string s, bool upper)
    {
        var sb = new StringBuilder(s.Length);
        foreach (var r in s.EnumerateRunes())
        {
            var l = Rune.ToLowerInvariant(r);
            var k = l.IsBmp ? SmallForm.IndexOf((char)l.Value) : -1;
            if (k >= 0)
                sb.Append(upper ? char.ToUpperInvariant(SmallLatin[k]) : SmallLatin[k]);
            else
                sb.Append((upper ? Rune.ToUpperInvariant(r) : Rune.ToLowerInvariant(r)).ToString());
        }
        return sb.ToString();
    }

    /// <summary>The repository that may offer the plugin: for an installed copy only the one it came from, else the first that lists it.</summary>
    public static string? PickRepo(string name, bool installed, string? originUrl, IEnumerable<string> repoUrls,
        Func<string, string, bool> lists, Func<string, bool> officialName)
    {
        if (officialName(name))
            return null;
        foreach (var url in repoUrls)
            if ((!installed || SameUrl(url, originUrl)) && lists(url, name))
                return url;
        return null;
    }

    /// <summary>Reads a list. Entries that fail CheckEntry are counted and dropped; any list header or signature is ignored.</summary>
    public static ThirdPartyList Parse(string url, byte[] json)
    {
        try
        {
            var repo = SignedLists.ParseRepo(json);
            var keep = new Dictionary<string, SignedPlugin>(StringComparer.OrdinalIgnoreCase);
            var refused = Math.Max(0, repo.Plugins.Count - MaxPlugins);
            foreach (var p in repo.Plugins.Take(MaxPlugins))
            {
                Clean(p);
                if (CheckEntry(p) != null)
                    refused++;
                else if (!keep.TryGetValue(p.InternalName, out var old) || SignedLists.CompareVersions(p.Version, old.Version) > 0)
                    keep[p.InternalName] = p;
            }
            return new ThirdPartyList(url, keep, null, refused);
        }
        catch (JsonException ex)
        {
            return new ThirdPartyList(url, null, "the list is not valid: " + ex.Message);
        }
    }

    /// <summary>Fetches and reads a list; never throws.</summary>
    public static async Task<ThirdPartyList> Fetch(string url, Func<string, long, TimeSpan, Task<byte[]>> get, TimeSpan timeout)
    {
        try
        {
            return Parse(url, await get(url, PluginSignature.MaxRepoBytes, timeout).ConfigureAwait(false));
        }
        catch (Exception ex)
        {
            return new ThirdPartyList(url, null, ex.Message);
        }
    }

    /// <summary>Checks a download against its entry, unpacks it with the official limits and returns the tree hash.
    /// Null on success, else the reason; dest is removed on failure.</summary>
    public static string? ExtractChecked(string zipPath, SignedPlugin p, string dest, out string tree)
    {
        tree = "";
        if (PluginSignature.ExtractZip(zipPath, p.Size, p.Sha256, dest, PluginSignature.MaxFiles, PluginSignature.MaxTreeBytes) is { } bad)
            return bad.Replace("the signed ", "the listed ");
        try
        {
            if (PluginSignature.CheckManifest(dest, p, a => Clip(a, 64, lines: false)) is { } wrong)
                return PluginSignature.Fail(dest, wrong.Replace("signed entry", "list entry"));
            if (PluginSignature.ManifestName(dest) is not { } name)
                return PluginSignature.Fail(dest, "plugin.json has a repeated key or an invalid name");
            var shown = Clip(name, 64, lines: false);
            if ((shown.Length > 0 ? shown : p.InternalName) != DisplayName(p))
                return PluginSignature.Fail(dest, "the plugin name in plugin.json does not match the list entry");
            tree = PluginSignature.TreeHash(dest);
            if (IsHash(p.TreeSha256) && tree != p.TreeSha256)
                return PluginSignature.Fail(dest, "unpacked files do not match the listed file hash");
            return null;
        }
        catch (Exception ex)
        {
            return PluginSignature.Fail(dest, "package could not be read: " + ex.Message);
        }
    }

    // List text is shown in the menu, and nothing in a third-party entry is signed.
    private static void Clean(SignedPlugin p)
    {
        PluginSignature.Normalize(p);
        p.Sha256 = p.Sha256.ToLowerInvariant();
        p.TreeSha256 = p.TreeSha256.ToLowerInvariant();
        p.Name = Clip(p.Name, 64, lines: false);
        p.Author = Clip(p.Author, 64, lines: false);
        p.Description = Clip(p.Description, 2000, lines: true);
        p.Changelog = Clip(p.Changelog, 2000, lines: true);
        p.Tags = p.Tags.Take(16).Select(t => Clip(t, 32, lines: false)).Where(t => t.Length > 0).ToArray();
        p.KeyId = "";
        p.Signature = "";
        p.Track = null;
        p.Released = null;
        p.History = null;
    }

    /// <summary>Drops control and format characters (keeping newlines when lines is set) and, without lines, line and paragraph separators; trims, and cuts to max UTF-16 units without splitting a pair.</summary>
    internal static string Clip(string s, int max, bool lines)
    {
        if (max <= 0)
            return "";
        var sb = new StringBuilder(Math.Min(s.Length, max + 2));
        foreach (var r in s.EnumerateRunes())
        {
            var cat = Rune.GetUnicodeCategory(r);
            if (lines && r.Value == '\n' || !Rune.IsControl(r) && cat != UnicodeCategory.Format
                && (lines || cat is not (UnicodeCategory.LineSeparator or UnicodeCategory.ParagraphSeparator)))
                sb.Append(r.ToString());
        }
        var t = sb.ToString().Trim();
        if (t.Length <= max)
            return t;
        var cut = char.IsHighSurrogate(t[max - 1]) ? max - 1 : max;
        return t[..cut].TrimEnd();
    }

    private static bool IsHash(string s) => s.Length == 64 && s.All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f');
}
