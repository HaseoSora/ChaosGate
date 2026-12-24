using System.Reflection;
using System.Text.RegularExpressions;

namespace ChaosGate;

// Packs a ChaosGate package folder into a release zip and its unsigned release entry. No key handling here.
internal static class AppReleaseTool
{
    public static string PackageVersion(string dir)
    {
        var dll = Path.Combine(dir, "ChaosGate.dll");
        var deps = Path.Combine(dir, "ChaosGate.deps.json");
        if (!File.Exists(dll) || !File.Exists(Path.Combine(dir, "ChaosGate.exe")) || !File.Exists(deps))
            throw new InvalidOperationException("not a ChaosGate package folder (ChaosGate.exe, ChaosGate.dll or ChaosGate.deps.json missing)");
        var named = Path.Combine(dir, "ChaosGate Launcher.exe");
        if (!File.Exists(named) || !File.ReadAllBytes(named).AsSpan().SequenceEqual(File.ReadAllBytes(Path.Combine(dir, "ChaosGate.exe"))))
            throw new InvalidOperationException("ChaosGate Launcher.exe is missing or differs from ChaosGate.exe");
        var m = Regex.Match(File.ReadAllText(deps), "\"ChaosGate/([0-9.]+)\"");
        if (!m.Success)
            throw new InvalidOperationException("ChaosGate.deps.json names no ChaosGate version");
        var depsVersion = m.Groups[1].Value;
        string asmVersion;
        try
        {
            asmVersion = AppReleases.VersionText(AssemblyName.GetAssemblyName(dll).Version);
        }
        catch (BadImageFormatException)
        {
            asmVersion = depsVersion;
        }
        if (asmVersion != depsVersion || !PluginSignature.ValidVersion(depsVersion))
            throw new InvalidOperationException($"ChaosGate.dll says {asmVersion}, ChaosGate.deps.json says {depsVersion}");
        return depsVersion;
    }

    /// <summary>Zips the package folder into outDir as ChaosGate-version.zip and returns its unsigned release entry.</summary>
    public static AppRelease Pack(string dir, string outDir, string urlBase, string notes, string minVersion, string? channel = null)
    {
        var root = Path.GetFullPath(dir);
        var version = PackageVersion(root);
        // A test version must sort below the next release, so it needs a fourth part: 0.8.7.1 before 0.8.8.
        if (channel == AppReleases.Beta && version.Count(c => c == '.') != 3)
            throw new InvalidOperationException($"test version {version} needs a fourth version part, for example {version}.1");
        if (Directory.Exists(Path.Combine(root, "data")))
            throw new InvalidOperationException("the package has a data folder; settings and logins must never ship");
        var files = Directory.GetFiles(root, "*", SearchOption.AllDirectories)
            .Select(f => Path.GetRelativePath(root, f).Replace('\\', '/'))
            .OrderBy(f => f, StringComparer.Ordinal)
            .ToList();
        foreach (var f in files)
        {
            if (!AppReleases.ValidPath(f))
                throw new InvalidOperationException("file name not allowed in a release: " + f);
            var ext = Path.GetExtension(f).ToLowerInvariant();
            if (ext is ".pdb" or ".log" or ".tmp" || Path.GetFileName(f).Equals("login.dat", StringComparison.OrdinalIgnoreCase))
                throw new InvalidOperationException("file must not ship: " + f);
        }
        Directory.CreateDirectory(outDir);
        var zipName = $"ChaosGate-{version}.zip";
        var zipPath = Path.Combine(outDir, zipName);
        ReleaseTool.MakeZip(root, zipPath, AppReleases.MaxFiles);
        var release = new AppRelease
        {
            Version = version,
            MinVersion = minVersion,
            Notes = notes.Replace("\r\n", "\n"),
            DownloadUrl = urlBase.TrimEnd('/') + "/" + zipName,
            Size = new FileInfo(zipPath).Length,
            Sha256 = PluginSignature.FileSha256(zipPath),
            TreeSha256 = PluginSignature.TreeHash(root),
            Files = files.Select(f => AppReleases.Describe(root, f)).ToList(),
            Channel = channel,
        };
        if (!PluginSignature.AppUrl(release.DownloadUrl))
            throw new InvalidOperationException("the download address must be a ChaosGate release on GitHub (https://" + PluginSignature.ReleaseHome + ")");
        if (!AppReleases.DownloadFitsChannel(release))
            throw new InvalidOperationException(channel == AppReleases.Beta
                ? "a test version must download from the beta release (https://" + PluginSignature.ReleaseHome + "download/beta/)"
                : "a normal release must not download from the beta release");
        if (release.Size > AppReleases.MaxZipBytes)
            throw new InvalidOperationException($"{zipName} is {release.Size} bytes; the limit is {AppReleases.MaxZipBytes}");
        return release;
    }

    /// <summary>Refuses a release that is not above a published one (main release when channel is null, else the beta release).
    /// A missing file means nothing is published yet.</summary>
    public static void RequireAbove(AppRelease release, string? publishedPath, string? channel, IReadOnlyList<string> keys)
    {
        if (publishedPath == null || !File.Exists(publishedPath))
            return;
        var p = AppReleases.Parse(File.ReadAllBytes(publishedPath));
        if (p.Channel != channel)
            throw new InvalidOperationException(publishedPath + " is not the " + (channel == null ? "main" : channel) + " release file");
        if (AppReleases.Check(p, keys) is { } bad)
            throw new InvalidOperationException(publishedPath + " does not verify: " + bad);
        if (AppReleases.Compare(release.Version, p.Version) <= 0)
            throw new InvalidOperationException($"ChaosGate {release.Version} is not above the published {(channel == null ? "release" : "test version")} {p.Version}");
    }

    /// <summary>Adds the published main release's notes below this release's own.</summary>
    public static void CarryNotes(AppRelease release, string? publishedPath, IReadOnlyList<string> keys)
    {
        if (publishedPath == null || !File.Exists(publishedPath))
            return;
        var p = AppReleases.Parse(File.ReadAllBytes(publishedPath));
        if (AppReleases.Check(p, keys) is { } bad)
            throw new InvalidOperationException(publishedPath + " does not verify: " + bad);
        release.Notes = AppReleases.WithHistory(release, p);
    }

    private static string? SafetyProblem(SafetyList s, IReadOnlyList<string> keys)
    {
        SignedLists.Normalize(s);
        return SignedLists.CheckSafety(s, keys);
    }

    /// <summary>The published release's kill list, checked, for the next release to carry; null when it has none.</summary>
    public static SafetyList? PublishedSafety(string? manifest, IReadOnlyList<string> keys)
    {
        if (manifest == null)
            return null;
        var s = AppReleases.Parse(File.ReadAllBytes(manifest)).Safety;
        if (s != null && SafetyProblem(s, keys) is { } bad)
            throw new InvalidOperationException("the published overlay kill list does not verify: " + bad);
        return s;
    }

    /// <summary>Adds or removes a client in the kill list; false when nothing changed. Seal afterwards.</summary>
    public static bool SetOverlayOff(AppRelease r, string client, bool off, string reason)
    {
        if (!SignedLists.ValidClient(client))
            throw new ArgumentException("--client must be a client version like v0.1.721a or a 64-hex exe hash");
        var key = SignedLists.NormalizeClient(client);
        r.Safety ??= new SafetyList();
        var list = r.Safety.OverlayOffForClients;
        var removed = list.RemoveAll(b => SignedLists.NormalizeClient(b.Client) == key);
        if (!off)
            return removed > 0;
        if (!SignedLists.ValidReason(reason.Trim()))
            throw new ArgumentException($"--reason must be 1 to {SignedLists.MaxReason} characters");
        list.Add(new ClientBlock { Client = key, Reason = reason.Trim() });
        return true;
    }

    public static void SealSafety(SafetyList s, byte[] seed)
    {
        s.Serial++;
        s.Generated = SignedLists.Now();
        SignedLists.SignSafety(s, seed);
    }

    /// <summary>Every problem found; empty when the release is signed by a trusted key and the zip (when given) checks out.</summary>
    public static List<string> Verify(string manifest, IReadOnlyList<string> keys, string? zip)
    {
        var problems = new List<string>();
        if (keys.Count == 0)
            problems.Add("no official keys are built in (run keygen with --keys-file, then rebuild)");
        var r = AppReleases.Parse(File.ReadAllBytes(manifest));
        if (AppReleases.Check(r, keys) is { } bad)
            problems.Add($"{r.Version}: {bad}");
        if (r.Safety != null && SafetyProblem(r.Safety, keys) is { } sbad)
            problems.Add("overlay kill list: " + sbad);
        if (!PluginSignature.AppUrl(r.DownloadUrl) || !AppReleases.DownloadFitsChannel(r))
            problems.Add($"{r.Version}: download address is not allowed");
        if (zip == null)
            return problems;
        var tmp = Path.Combine(Path.GetTempPath(), "chaosgate-app-verify-" + Guid.NewGuid().ToString("N"));
        try
        {
            if (AppReleases.ExtractChecked(zip, r, tmp) is { } zbad)
                problems.Add($"{r.Version}: {zbad}");
        }
        finally
        {
            if (Directory.Exists(tmp))
                Directory.Delete(tmp, true);
        }
        return problems;
    }
}
