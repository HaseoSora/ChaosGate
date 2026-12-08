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
        var m = JsonSerializer.Deserialize<PluginJson>(File.ReadAllText(Path.Combine(pluginDir, "plugin.json")), PluginSignature.Json)
                ?? throw new InvalidOperationException("plugin.json is empty");
        if (!PluginSignature.ValidName(m.InternalName))
            throw new InvalidOperationException($"InternalName '{m.InternalName}' is not allowed");
        if (!PluginSignature.ValidVersion(m.Version))
            throw new InvalidOperationException($"Version '{m.Version}' must be like 1.2.3");
        if (m.Assembly.Length == 0 || !File.Exists(Path.Combine(pluginDir, m.Assembly)))
            throw new InvalidOperationException($"{m.Assembly} is missing");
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
            DownloadUrl = urlBase.TrimEnd('/') + "/" + zipName,
            Size = size,
            Sha256 = PluginSignature.FileSha256(zipPath),
            TreeSha256 = PluginSignature.TreeHash(pluginDir),
        };
        PluginSignature.Normalize(entry);
        if (!PluginSignature.AllowedUrl(entry.DownloadUrl))
            throw new InvalidOperationException("the download address must be a ChaosGate release on GitHub (https://" + PluginSignature.ReleaseHome + ")");
        return entry;
    }

    public static PluginRepo LoadRepo(string path)
    {
        if (!File.Exists(path))
            return new PluginRepo();
        var repo = JsonSerializer.Deserialize<PluginRepo>(File.ReadAllText(path), PluginSignature.Json) ?? new PluginRepo();
        repo.Plugins ??= new List<SignedPlugin>();
        foreach (var p in repo.Plugins)
            PluginSignature.Normalize(p);
        return repo;
    }

    public static void SaveRepo(PluginRepo repo, string path)
    {
        repo.Plugins = repo.Plugins.OrderBy(p => p.InternalName, StringComparer.OrdinalIgnoreCase).ToList();
        File.WriteAllText(path + ".tmp", JsonSerializer.Serialize(repo, PluginSignature.Json) + "\n");
        File.Move(path + ".tmp", path, overwrite: true);
    }

    public static void Merge(PluginRepo repo, SignedPlugin entry)
    {
        repo.Plugins.RemoveAll(p => p.InternalName.Equals(entry.InternalName, StringComparison.OrdinalIgnoreCase));
        repo.Plugins.Add(entry);
    }

    /// <summary>Every problem found; empty when each entry is signed by a trusted key and its zip (when present) checks out.</summary>
    public static List<string> Verify(PluginRepo repo, IReadOnlyList<string> keys, string? zipDir)
    {
        var problems = new List<string>();
        if (keys.Count == 0)
            problems.Add("no official keys are built in (run keygen with --keys-file, then rebuild)");
        foreach (var p in repo.Plugins)
        {
            var what = $"{p.InternalName} {p.Version}";
            if (PluginSignature.Check(p, keys) is { } bad)
                problems.Add($"{what}: {bad}");
            if (!PluginSignature.AllowedUrl(p.DownloadUrl))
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

    private static readonly Regex KeyBlock = new(@"(public static readonly string\[\] Ed25519 =\s*\{)(?<body>.*?)(\s*\};)", RegexOptions.Singleline);
    private static readonly Regex KeyString = new("\"([A-Za-z0-9+/]{43}=)\"");

    /// <summary>Adds a public key to OfficialKeys.cs; false when it was already there.</summary>
    public static bool AddKey(string keysFile, string publicKey)
    {
        var text = File.ReadAllText(keysFile);
        var m = KeyBlock.Match(text);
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
