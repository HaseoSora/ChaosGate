using System.IO.Compression;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace ChaosGate;

// Packs plugin folders into release zips and keeps the signed plugin list. No key handling here.
internal static class ReleaseTool
{
    private static readonly DateTimeOffset ZipTime = new(2000, 1, 1, 0, 0, 0, TimeSpan.Zero);

    private sealed class PluginJson
    {
        public string InternalName { get; set; } = "";
        public string Name { get; set; } = "";
        public string Author { get; set; } = "";
        public string Version { get; set; } = "";
        public string Description { get; set; } = "";
        public string Changelog { get; set; } = "";
        public string Assembly { get; set; } = "";
        public string[] Tags { get; set; } = Array.Empty<string>();
        public int ApiLevel { get; set; } = 1;
        public string[] Clients { get; set; } = Array.Empty<string>();
    }

    // Same bytes for the same files: sorted entries, fixed timestamps.
    public static void MakeZip(string dir, string zipPath, int maxFiles = PluginSignature.MaxFiles)
    {
        var root = Path.GetFullPath(dir);
        var files = Directory.GetFiles(root, "*", SearchOption.AllDirectories)
            .Select(f => (Rel: Path.GetRelativePath(root, f).Replace('\\', '/'), Full: f))
            .OrderBy(f => f.Rel, StringComparer.Ordinal)
            .ToList();
        if (files.Count > maxFiles)
            throw new InvalidOperationException($"{files.Count} files; the limit is {maxFiles}");
        if (File.Exists(zipPath))
            File.Delete(zipPath);
        using var zip = ZipFile.Open(zipPath, ZipArchiveMode.Create);
        foreach (var (rel, full) in files)
        {
            var e = zip.CreateEntry(rel, CompressionLevel.Optimal);
            e.LastWriteTime = ZipTime;
            using var dst = e.Open();
            using var src = File.OpenRead(full);
            src.CopyTo(dst);
        }
    }

    /// <summary>Zips one plugin folder into outDir and returns its unsigned entry.</summary>
    public static SignedPlugin Pack(string pluginDir, string outDir, string urlBase)
    {
        if (PluginSignature.ManifestName(pluginDir) == null)
            throw new InvalidOperationException("plugin.json repeats a key or has a Name that is not text");
        var m = JsonSerializer.Deserialize<PluginJson>(File.ReadAllText(Path.Combine(pluginDir, "plugin.json")), PluginSignature.Json)
                ?? throw new InvalidOperationException("plugin.json is empty");
        if (!PluginSignature.ValidName(m.InternalName))
            throw new InvalidOperationException($"InternalName '{m.InternalName}' is not allowed");
        if (!PluginSignature.ValidVersion(m.Version))
            throw new InvalidOperationException($"Version '{m.Version}' must be like 1.2.3");
        if (m.Assembly.Length == 0 || !File.Exists(Path.Combine(pluginDir, m.Assembly)))
            throw new InvalidOperationException($"{m.Assembly} is missing");
        m.Clients ??= Array.Empty<string>();
        if (m.Clients.Length > SignedLists.MaxClients || m.Clients.Any(c => c == null || !SignedLists.ValidClient(c)))
            throw new InvalidOperationException("Clients must hold client versions like \"v0.1.720a\" or 64-hex exe hashes");
        Directory.CreateDirectory(outDir);
        var zipName = $"{m.InternalName}-{m.Version}.zip";
        var zipPath = Path.Combine(outDir, zipName);
        MakeZip(pluginDir, zipPath);
        var size = new FileInfo(zipPath).Length;
        if (size > PluginSignature.MaxZipBytes)
            throw new InvalidOperationException($"{zipName} is {size} bytes; the limit is {PluginSignature.MaxZipBytes}");
        var entry = new SignedPlugin
        {
            InternalName = m.InternalName,
            Name = m.Name ?? "",
            Author = m.Author ?? "",
            Version = m.Version,
            ApiLevel = m.ApiLevel,
            Description = m.Description ?? "",
            Changelog = m.Changelog ?? "",
            Tags = m.Tags ?? Array.Empty<string>(),
            Clients = m.Clients,
            DownloadUrl = urlBase.TrimEnd('/') + "/" + zipName,
            Size = size,
            Sha256 = PluginSignature.FileSha256(zipPath),
            TreeSha256 = PluginSignature.TreeHash(pluginDir),
            Released = SignedLists.Today(),
        };
        PluginSignature.Normalize(entry);
        if (!PluginSignature.PluginUrl(entry.DownloadUrl))
            throw new InvalidOperationException("the download address must be a release of the plugins repository (https://" + PluginSignature.PluginReleaseHome + ")");
        return entry;
    }

    public static PluginRepo LoadRepo(string path)
    {
        if (!File.Exists(path))
            return new PluginRepo();
        var repo = JsonSerializer.Deserialize<PluginRepo>(File.ReadAllText(path), PluginSignature.Json) ?? new PluginRepo();
        repo.Plugins ??= new List<SignedPlugin>();
        repo.Plugins.RemoveAll(p => p == null);
        if (repo.List != null)
            SignedLists.Normalize(repo.List);
        SignedLists.MarkTrack(repo);
        return repo;
    }

    /// <summary>Next serial, current time, signature over the header and every entry. Run once per publish.</summary>
    public static void Seal(PluginRepo repo, byte[] seed, bool testing = false)
    {
        if (repo.List != null && repo.List.Track != (testing ? SignedLists.Testing : null))
            throw new InvalidOperationException(testing ? "this is the main plugin list, not the testing list" : "this is the testing plugin list; pass --track testing");
        repo.List ??= new ListHeader { Track = testing ? SignedLists.Testing : null };
        repo.List.Serial++;
        repo.List.Generated = SignedLists.Now();
        SignedLists.SignList(repo, seed);
    }

    /// <summary>Records a revocation (replacing an earlier one for the plugin) and drops the revoked entries, so older
    /// ChaosGate versions stop offering them. Returns the dropped entries. Seal afterwards.</summary>
    public static List<SignedPlugin> Revoke(PluginRepo repo, string name, string upTo, string reason)
    {
        var r = new Revocation { InternalName = name, UpTo = upTo.Equals(SignedLists.All, StringComparison.OrdinalIgnoreCase) ? SignedLists.All : upTo, Reason = reason.Trim() };
        if (!SignedLists.ValidRevocation(r))
            throw new ArgumentException($"revoke needs a plugin name, --upto with a version or \"all\", and a reason of 1 to {SignedLists.MaxReason} characters");
        repo.List ??= new ListHeader();
        repo.List.Revoked.RemoveAll(x => x.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase));
        repo.List.Revoked.Add(r);
        var dropped = repo.Plugins.Where(p => SignedLists.RevokedBy(repo.List, p.InternalName, p.Version) != null).ToList();
        repo.Plugins.RemoveAll(dropped.Contains);
        return dropped;
    }

    public static int Unrevoke(PluginRepo repo, string name) =>
        repo.List?.Revoked.RemoveAll(x => x.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase)) ?? 0;

    public static void SaveRepo(PluginRepo repo, string path)
    {
        repo.Plugins = repo.Plugins.OrderBy(p => p.InternalName, StringComparer.OrdinalIgnoreCase).ToList();
        File.WriteAllText(path + ".tmp", JsonSerializer.Serialize(repo, PluginSignature.Json) + "\n");
        File.Move(path + ".tmp", path, overwrite: true);
    }

    /// <summary>Replaces the plugin's entry; the replaced entry and its history become the new entry's history.</summary>
    public static void Merge(PluginRepo repo, SignedPlugin entry)
    {
        var prev = repo.Plugins.FirstOrDefault(p => p.InternalName.Equals(entry.InternalName, StringComparison.OrdinalIgnoreCase));
        entry.History = CarryHistory(prev, entry);
        repo.Plugins.RemoveAll(p => p.InternalName.Equals(entry.InternalName, StringComparison.OrdinalIgnoreCase));
        repo.Plugins.Add(entry);
    }

    /// <summary>Earlier versions for entry: the previous entry (when lower) and its history, newest first, one per version.</summary>
    public static List<PluginHistory>? CarryHistory(SignedPlugin? prev, SignedPlugin entry)
    {
        var all = new List<PluginHistory>();
        if (prev != null)
        {
            all.Add(new PluginHistory { Version = prev.Version, Released = prev.Released ?? "", Changelog = ChangelogLine(prev.Changelog, prev.Version) });
            all.AddRange(prev.History ?? new List<PluginHistory>());
        }
        all.AddRange(entry.History ?? new List<PluginHistory>());
        var kept = new List<PluginHistory>();
        foreach (var h in all.Where(h => PluginSignature.ValidVersion(h.Version) && SignedLists.CompareVersions(h.Version, entry.Version) < 0)
                     .OrderByDescending(h => h.Version, Comparer<string>.Create(SignedLists.CompareVersions)))
        {
            if (kept.Count == SignedLists.MaxHistory)
                break;
            if (kept.Any(k => SignedLists.CompareVersions(k.Version, h.Version) == 0))
                continue;
            kept.Add(new PluginHistory
            {
                Version = h.Version,
                Released = SignedLists.ValidDate(h.Released ?? "") ? h.Released! : "",
                Changelog = Clip(h.Changelog ?? ""),
            });
        }
        return kept.Count == 0 ? null : kept;
    }

    /// <summary>The changelog line for version ("0.13.5: text" gives "text"), else the first line.</summary>
    public static string ChangelogLine(string changelog, string version)
    {
        var lines = changelog.Split('\n').Select(l => l.Trim()).Where(l => l.Length > 0).ToList();
        var mine = lines.FirstOrDefault(l => l.StartsWith(version + ":", StringComparison.Ordinal));
        return Clip(mine != null ? mine[(version.Length + 1)..].Trim() : lines.FirstOrDefault() ?? "");
    }

    private static string Clip(string s)
    {
        s = new string(s.Where(c => !char.IsControl(c)).ToArray()).Trim();
        return s.Length <= SignedLists.MaxHistoryLine ? s : s[..(SignedLists.MaxHistoryLine - 3)] + "...";
    }

    public static SignedPlugin? Find(PluginRepo repo, string name) =>
        repo.Plugins.FirstOrDefault(p => p.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase));

    /// <summary>Refuses a testing entry that is not above the plugin's stable version.</summary>
    public static void RequireAboveStable(PluginRepo stable, SignedPlugin entry)
    {
        if (Find(stable, entry.InternalName) is { } s && SignedLists.CompareVersions(entry.Version, s.Version) <= 0)
            throw new InvalidOperationException($"{entry.InternalName} {entry.Version} is not above the stable version {s.Version}; testing versions must be higher");
    }

    /// <summary>Signs entry into the updates list and drops what the main list has caught up with or no longer lets in.</summary>
    public static void MergeUpdate(PluginRepo updates, PluginRepo main, SignedPlugin entry, byte[] seed)
    {
        var listed = Find(main, entry.InternalName);
        if (SignedLists.UpdateRefusal(listed, entry) is { } refused)
            throw new InvalidOperationException($"{entry.InternalName} {entry.Version}: {refused}");
        RequireNotRevoked(main, entry, "the main list");
        if (Find(updates, entry.InternalName) is { } u && SignedLists.CompareVersions(entry.Version, u.Version) <= 0)
            throw new InvalidOperationException($"{entry.InternalName} {entry.Version} is not above {u.Version}, which is in the updates list");
        entry.Track = SignedLists.Updates;
        entry.History = CarryHistory(listed, entry);
        PluginSignature.Sign(entry, seed);
        Merge(updates, entry);
        updates.Plugins.RemoveAll(p => SignedLists.UpdateRefusal(Find(main, p.InternalName), p) != null || SignedLists.RevokedBy(main.List, p.InternalName, p.Version) != null);
        updates.List ??= new ListHeader { Track = SignedLists.Updates };
        // Time based, so a list that has to start over is still newer than the one players have seen.
        updates.List.Serial = Math.Max(updates.List.Serial + 1, DateTimeOffset.UtcNow.ToUnixTimeSeconds());
        updates.List.Generated = SignedLists.Now();
        SignedLists.SignList(updates, seed);
    }

    /// <summary>Drops testing entries that a stable entry has caught up with. Returns them.</summary>
    public static List<SignedPlugin> PruneBelowStable(PluginRepo testing, PluginRepo stable)
    {
        var dropped = testing.Plugins.Where(t => Find(stable, t.InternalName) is { } s && SignedLists.CompareVersions(t.Version, s.Version) <= 0).ToList();
        testing.Plugins.RemoveAll(dropped.Contains);
        return dropped;
    }

    /// <summary>Moves a tested version, or an owner's update, into the main list: same zip and hashes, signed again under the main domain.</summary>
    public static SignedPlugin Promote(PluginRepo stable, PluginRepo testing, string name, string version, byte[] seed)
    {
        var t = testing.Plugins.FirstOrDefault(p => p.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase) && p.Version == version)
                ?? throw new InvalidOperationException($"{name} {version} is not in the given list");
        if (testing.List?.Track == SignedLists.Updates && SignedLists.UpdateRefusal(Find(stable, name), t) is { } refused)
            throw new InvalidOperationException($"{name} {version}: {refused}");
        if (SignedLists.RevokedFor(t.InternalName, t.Version, stable.List, SignedLists.ReleasedIn(stable, name), testing.List) != null)
            throw new InvalidOperationException($"{name} {version} is revoked");
        if (Find(stable, name) is { } s && SignedLists.CompareVersions(version, s.Version) <= 0)
            throw new InvalidOperationException($"{name} {version} is not above the stable version {s.Version}");
        var entry = JsonSerializer.Deserialize<SignedPlugin>(JsonSerializer.Serialize(t, PluginSignature.Json), PluginSignature.Json)!;
        PluginSignature.Normalize(entry);
        entry.Track = null;
        // An owner's update was already released, so its date and the versions before it stay.
        if (t.Track != SignedLists.Updates)
        {
            entry.History = null;
            entry.Released = SignedLists.Today();
        }
        PluginSignature.Sign(entry, seed);
        Merge(stable, entry);
        return entry;
    }

    public static void RequireNotRevoked(PluginRepo? list, SignedPlugin entry, string what)
    {
        if (SignedLists.RevokedBy(list?.List, entry.InternalName, entry.Version) != null)
            throw new InvalidOperationException($"{entry.InternalName} {entry.Version} is revoked in {what}; release a higher version");
    }

    /// <summary>Refuses a testing-list revocation aimed at a version the main list released, or at all versions of a plugin
    /// the main list has, unless forced. Clients never apply a testing revocation to a released version.</summary>
    public static void RequireTestingScope(PluginRepo? stable, string name, string upTo, bool force)
    {
        if (force || SignedLists.ReleasedIn(stable, name) is not { } released)
            return;
        if (upTo.Equals(SignedLists.All, StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException($"{name} is in the main list; a testing revocation of all versions would also block every later testing version. Revoke up to a testing version, or pass --force yes");
        if (released.Any(v => SignedLists.CompareVersions(v, upTo) == 0))
            throw new InvalidOperationException($"{name} {upTo} was released in the main list; revoke it there, or pass --force yes");
    }

    /// <summary>Every problem found; empty when each entry is signed by a trusted key and its zip (when present) checks out.</summary>
    public static List<string> Verify(PluginRepo repo, IReadOnlyList<string> keys, string? zipDir)
    {
        var problems = new List<string>();
        if (keys.Count == 0)
            problems.Add("no official keys are built in (run keygen with --keys-file, then rebuild)");
        if (SignedLists.CheckList(repo, keys) is { } listBad)
            problems.Add(listBad + (repo.List == null ? " (run seal)" : ""));
        foreach (var p in repo.Plugins)
        {
            var what = $"{p.InternalName} {p.Version}";
            if (PluginSignature.Check(p, keys) is { } bad)
                problems.Add($"{what}: {bad}");
            if (!PluginSignature.PluginUrl(p.DownloadUrl))
                problems.Add($"{what}: download address is not allowed");
            if (zipDir == null)
                continue;
            var zip = Path.Combine(zipDir, Path.GetFileName(new Uri(p.DownloadUrl).AbsolutePath));
            if (!File.Exists(zip))
                continue;
            var tmp = Path.Combine(Path.GetTempPath(), "chaosgate-verify-" + Guid.NewGuid().ToString("N"));
            try
            {
                if (PluginSignature.ExtractChecked(zip, p, tmp) is { } zbad)
                    problems.Add($"{what}: {zbad}");
            }
            finally
            {
                if (Directory.Exists(tmp))
                    Directory.Delete(tmp, true);
            }
        }
        return problems;
    }

    private static Regex KeyBlock(string array) => new(@"(public static readonly string\[\] " + array + @" =\s*\{)(?<body>.*?)(\s*\};)", RegexOptions.Singleline);
    private static readonly Regex KeyString = new("\"([A-Za-z0-9+/]{43}=)\"");

    /// <summary>Adds a public key to OfficialKeys.cs; false when it was already there.</summary>
    public static bool AddKey(string keysFile, string publicKey, string array = "Ed25519")
    {
        var text = File.ReadAllText(keysFile);
        var m = KeyBlock(array).Match(text);
        if (!m.Success)
            throw new InvalidOperationException("the key list was not found in " + keysFile);
        var keys = KeyString.Matches(m.Groups["body"].Value).Select(x => x.Groups[1].Value).ToList();
        if (keys.Contains(publicKey))
            return false;
        keys.Add(publicKey);
        var nl = text.Contains("\r\n") ? "\r\n" : "\n";
        var body = string.Concat(keys.Select(k => $"{nl}        \"{k}\","));
        File.WriteAllText(keysFile, text[..m.Groups["body"].Index] + body + text[(m.Groups["body"].Index + m.Groups["body"].Length)..]);
        return true;
    }
}
