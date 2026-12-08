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
        var m = Regex.Match(File.ReadAllText(deps), "\"ChaosGate/([0-9.]+)\"");
        if (!m.Success)
            throw new InvalidOperationException("ChaosGate.deps.json names no ChaosGate version");
        var depsVersion = m.Groups[1].Value;
        string asmVersion;
        try
        {
            asmVersion = AssemblyName.GetAssemblyName(dll).Version?.ToString(3) ?? "";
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
    public static AppRelease Pack(string dir, string outDir, string urlBase, string notes, string minVersion)
    {
        var root = Path.GetFullPath(dir);
        var version = PackageVersion(root);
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
        };
        if (!PluginSignature.AllowedUrl(release.DownloadUrl))
            throw new InvalidOperationException("the download address must be a ChaosGate release on GitHub (https://" + PluginSignature.ReleaseHome + ")");
        if (release.Size > AppReleases.MaxZipBytes)
            throw new InvalidOperationException($"{zipName} is {release.Size} bytes; the limit is {AppReleases.MaxZipBytes}");
        return release;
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
        if (!PluginSignature.AllowedUrl(r.DownloadUrl))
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
