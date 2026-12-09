using System.Security.Cryptography;

namespace ChaosGate;

// File work on plugin folders. Holds no state, so worker tasks can call it.
internal static class PluginFiles
{
    /// <summary>Copies a file that could not be read to NAME.bad, or NAME.bad-TIME when that exists. The copy's path; null when none was made.</summary>
    public static string? KeepBadCopy(string path)
    {
        try
        {
            var copy = path + ".bad";
            if (File.Exists(copy))
                copy = path + ".bad-" + DateTime.Now.ToString("yyyyMMdd-HHmmss", System.Globalization.CultureInfo.InvariantCulture);
            File.Copy(path, copy, overwrite: false);
            return copy;
        }
        catch (Exception)
        {
            return null;
        }
    }

    /// <summary>SHA-256 of the folder's top-level files in name order; empty when one cannot be read.</summary>
    public static string Hash(string dir)
    {
        try
        {
            using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            var buffer = new byte[81920];
            foreach (var f in Directory.GetFiles(dir).OrderBy(f => f, StringComparer.OrdinalIgnoreCase))
            {
                using var s = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.Read, 1, FileOptions.SequentialScan);
                int n;
                while ((n = s.Read(buffer, 0, buffer.Length)) > 0)
                    sha.AppendData(buffer, 0, n);
            }
            return Convert.ToHexString(sha.GetHashAndReset());
        }
        catch (Exception)
        {
            return "";
        }
    }

    /// <summary>Names, sizes and write times of the folder's files, to tell whether a stored hash still applies. Throws when the folder is gone.</summary>
    public static string Stamp(string dir, bool tree)
    {
        var root = new DirectoryInfo(dir);
        long count = 0, size = 0, a = 0, b = 0;
        foreach (var f in root.EnumerateFiles("*", tree ? SearchOption.AllDirectories : SearchOption.TopDirectoryOnly))
        {
            var rel = f.FullName.Length > root.FullName.Length ? f.FullName[root.FullName.Length..].ToUpperInvariant() : f.Name.ToUpperInvariant();
            var len = f.Length;
            var time = f.LastWriteTimeUtc.Ticks;
            count++;
            size += len;
            // Summed, so the enumeration order does not matter.
            a += HashCode.Combine(rel, len, time);
            b += HashCode.Combine(time, rel.Length, len, rel);
        }
        return $"{count}/{size}/{a:x}/{b:x}";
    }

    public static void CopyDirectory(string from, string to)
    {
        Directory.CreateDirectory(to);
        foreach (var f in Directory.GetFiles(from))
            File.Copy(f, Path.Combine(to, Path.GetFileName(f)), overwrite: true);
        foreach (var d in Directory.GetDirectories(from))
            CopyDirectory(d, Path.Combine(to, Path.GetFileName(d)));
    }

    /// <summary>True for install staging names: "Name.tag.new" or "Name.tag.old" with an 8-digit hex tag, or the untagged legacy "Name.new" or "Name.old".</summary>
    public static bool ParseStaging(string folder, out string name, out bool isNew, out bool tagged)
    {
        name = "";
        tagged = false;
        isNew = folder.EndsWith(".new", StringComparison.OrdinalIgnoreCase);
        if (!isNew && !folder.EndsWith(".old", StringComparison.OrdinalIgnoreCase))
            return false;
        var rest = folder[..^4];
        var dot = rest.LastIndexOf('.');
        if (dot > 0 && rest.Length - dot == 9 && rest[(dot + 1)..].All(c => c is >= '0' and <= '9' or >= 'a' and <= 'f')
            && PluginSignature.ValidName(rest[..dot]))
        {
            name = rest[..dot];
            tagged = true;
            return true;
        }
        if (!PluginSignature.ValidName(rest))
            return false;
        name = rest;
        return true;
    }

    /// <summary>The tagged ".old" folders left for this plugin.</summary>
    public static List<string> TaggedOld(string root, string name)
    {
        var list = new List<string>();
        foreach (var dir in Directory.GetDirectories(root))
            if (ParseStaging(Path.GetFileName(dir), out var n, out var isNew, out var tagged) && tagged && !isNew
                && n.Equals(name, StringComparison.OrdinalIgnoreCase))
                list.Add(dir);
        return list;
    }

    /// <summary>Renames the only tagged ".old" copy back when the plugin folder is missing. Null when there was nothing to do, else what happened.</summary>
    public static string? RestoreOld(string root, string name)
    {
        var target = Path.Combine(root, name);
        if (Directory.Exists(target))
            return null;
        var olds = TaggedOld(root, name);
        if (olds.Count != 1)
            return olds.Count == 0 ? null : $"{name}: {olds.Count} old copies and no installed one; left for a manual choice";
        try
        {
            Directory.Move(olds[0], target);
            return $"{name}: restored the previous version from {olds[0]}";
        }
        catch (Exception ex)
        {
            return $"{name}: previous version left in {olds[0]}: {ex.Message}";
        }
    }

    /// <summary>Restores interrupted installs, then deletes staging folders whose plugin folder is in place. Returns lines to log.</summary>
    public static List<string> CleanStaging(string root)
    {
        var log = new List<string>();
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var dir in Directory.GetDirectories(root))
            if (ParseStaging(Path.GetFileName(dir), out var n, out _, out _))
                names.Add(n);
        foreach (var name in names)
            if (RestoreOld(root, name) is { } restored)
                log.Add(restored);
        foreach (var dir in Directory.GetDirectories(root))
        {
            if (!ParseStaging(Path.GetFileName(dir), out var name, out var isNew, out var tagged))
                continue;
            var installed = Directory.Exists(Path.Combine(root, name));
            // An untagged ".old" may be a hand-made backup; with no plugin folder an old copy may be the only one left.
            var stale = tagged ? installed || isNew && TaggedOld(root, name).Count == 0 : isNew && installed;
            if (stale && Delete(dir) is { } why)
                log.Add($"leftover {dir} not removed: {why}");
        }
        return log;
    }

    /// <summary>Null when the folder is gone afterwards, else why it is not.</summary>
    public static string? Delete(string dir)
    {
        try
        {
            if (Directory.Exists(dir))
                Directory.Delete(dir, true);
            return null;
        }
        catch (Exception ex)
        {
            return ex.Message;
        }
    }
}
