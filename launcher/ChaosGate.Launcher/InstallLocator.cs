namespace ChaosGate.Launcher;

public static class InstallLocator
{
    // An install keeps the old launcher name until the official launcher updates itself.
    public static readonly string[] OfficialLauncherNames = { "Epitaph Launcher.exe", "Re-Fragment Launcher.exe" };
    public const string OfficialLauncherName = "Epitaph Launcher.exe";

    /// <summary>The game's install root: the official launcher or the client exe under Data.</summary>
    public static bool IsGameFolder(string dir)
    {
        try
        {
            if (OfficialLauncherNames.Any(n => File.Exists(Path.Combine(dir, n)))
                || GameLauncher.KnownClients.Any(n => File.Exists(Path.Combine(dir, "Data", n + ".exe"))))
                return true;
            // A renamed official launcher, by version info; ChaosGate's own exes are skipped.
            foreach (var exe in Directory.EnumerateFiles(dir, "*.exe"))
            {
                var name = Path.GetFileName(exe);
                if (name.Equals(AppUpdater.ExeName, StringComparison.OrdinalIgnoreCase)
                    || name.Equals(AppUpdater.LegacyExeName, StringComparison.OrdinalIgnoreCase))
                    continue;
                try
                {
                    var v = System.Diagnostics.FileVersionInfo.GetVersionInfo(exe);
                    if (IsOfficialLauncher(v.ProductName, v.OriginalFilename, v.InternalName))
                        return true;
                }
                catch (Exception)
                {
                }
            }
            return false;
        }
        catch (Exception)
        {
            return false;
        }
    }

    // Known names first; a renamed file is found by its version info, only next to Data\launcher.json.
    public static string? OfficialLauncherIn(string root)
    {
        var known = OfficialLauncherNames.Select(n => Path.Combine(root, n)).FirstOrDefault(File.Exists);
        if (known != null || !File.Exists(Path.Combine(root, "Data", "launcher.json")))
            return known;
        IEnumerable<string> files;
        try
        {
            files = Directory.EnumerateFiles(root, "*.exe").ToList();
        }
        catch (Exception)
        {
            return null;
        }
        foreach (var exe in files)
        {
            if (!Path.GetExtension(exe).Equals(".exe", StringComparison.OrdinalIgnoreCase))
                continue;
            try
            {
                var v = System.Diagnostics.FileVersionInfo.GetVersionInfo(exe);
                if (IsOfficialLauncher(v.ProductName, v.OriginalFilename, v.InternalName))
                    return exe;
            }
            catch (Exception)
            {
            }
        }
        return null;
    }

    public static bool IsOfficialLauncher(string? product, string? originalName, string? internalName)
    {
        if (OfficialLauncherNames.Any(n => n.Equals(originalName, StringComparison.OrdinalIgnoreCase) || n.Equals(internalName, StringComparison.OrdinalIgnoreCase)))
            return true;
        var p = product ?? "";
        return p.Contains("Launcher", StringComparison.OrdinalIgnoreCase)
               && (p.Contains("Epitaph", StringComparison.OrdinalIgnoreCase) || p.Contains("Re-Fragment", StringComparison.OrdinalIgnoreCase));
    }

    public static bool LooksValid(string? root) =>
        !string.IsNullOrWhiteSpace(root)
        && Directory.Exists(Path.Combine(root, "Data"))
        && OfficialLauncherIn(root) != null;

    // Accepts the install folder itself, its Data folder, or a folder that holds the install.
    public static string? Normalize(string picked)
    {
        try
        {
            var full = Path.GetFullPath(picked);
            if (LooksValid(full))
                return full;
            var parent = Path.GetDirectoryName(full);
            if (parent != null && LooksValid(parent))
                return parent;
            foreach (var sub in Directory.EnumerateDirectories(full))
                if (LooksValid(sub))
                    return sub;
        }
        catch (Exception)
        {
        }
        return null;
    }

    public static string? Detect()
    {
        foreach (var dir in Candidates())
        {
            try
            {
                var found = Normalize(dir);
                if (found != null)
                    return found;
            }
            catch (Exception)
            {
            }
        }
        return null;
    }

    private static IEnumerable<string> Candidates()
    {
        foreach (var hit in FromRunningLauncher())
            yield return hit;
        foreach (var hit in FromShortcuts())
            yield return hit;

        var dir = new DirectoryInfo(LauncherSettings.AppDir);
        for (var i = 0; i < 3 && dir != null; i++, dir = dir.Parent)
            yield return dir.FullName;

        string[] names = { "Re-Fragmented", "Re-Fragment", "ReFragmented", "Re-Epitaph", "Epitaph", "Dothack Epitaph" };
        var bases = new List<string>
        {
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Programs"),
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles),
            Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86),
            Environment.GetFolderPath(Environment.SpecialFolder.Desktop),
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Downloads"),
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Games"),
        };
        foreach (var drive in DriveInfo.GetDrives().Where(d => d.DriveType == DriveType.Fixed && d.IsReady))
        {
            bases.Add(drive.RootDirectory.FullName);
            bases.Add(Path.Combine(drive.RootDirectory.FullName, "Games"));
        }
        foreach (var b in bases.ToList())
            if (Directory.Exists(b))
                foreach (var sub in SafeDirs(b))
                    bases.Add(sub);
        foreach (var b in bases.Where(b => b.Length > 0).Distinct(StringComparer.OrdinalIgnoreCase))
            foreach (var n in names)
                yield return Path.Combine(b, n);
    }

    private static IEnumerable<string> SafeDirs(string dir)
    {
        try { return Directory.GetDirectories(dir); }
        catch (Exception) { return Array.Empty<string>(); }
    }

    private static IEnumerable<string> FromRunningLauncher()
    {
        var found = new List<string>();
        foreach (var p in OfficialLauncherNames.SelectMany(n => System.Diagnostics.Process.GetProcessesByName(Path.GetFileNameWithoutExtension(n))))
        {
            using (p)
            {
                try
                {
                    var dir = Path.GetDirectoryName(p.MainModule?.FileName);
                    if (dir != null)
                        found.Add(dir);
                }
                catch (Exception)
                {
                }
            }
        }
        return found;
    }

    /// <summary>Whether a shortcut file is named after the game, by its old or new name.</summary>
    public static bool IsGameShortcut(string path)
    {
        var name = Path.GetFileName(path);
        return name.Contains("epitaph", StringComparison.OrdinalIgnoreCase) || name.Contains("fragment", StringComparison.OrdinalIgnoreCase);
    }

    // Desktop and Start menu shortcuts made by the official installer point at the install folder.
    private static IEnumerable<string> FromShortcuts()
    {
        var found = new List<string>();
        Type? shellType = Type.GetTypeFromProgID("WScript.Shell");
        if (shellType == null)
            return found;
        dynamic? shell = null;
        try
        {
            shell = Activator.CreateInstance(shellType);
            var folders = new[]
            {
                Environment.SpecialFolder.Desktop, Environment.SpecialFolder.CommonDesktopDirectory,
                Environment.SpecialFolder.StartMenu, Environment.SpecialFolder.CommonStartMenu,
            };
            foreach (var f in folders)
            {
                var root = Environment.GetFolderPath(f);
                if (root.Length == 0 || !Directory.Exists(root))
                    continue;
                IEnumerable<string> links;
                try { links = Directory.EnumerateFiles(root, "*.lnk", new EnumerationOptions { RecurseSubdirectories = true, IgnoreInaccessible = true, MaxRecursionDepth = 3 }).ToList(); }
                catch (Exception) { continue; }
                foreach (var link in links.Where(IsGameShortcut))
                {
                    dynamic? shortcut = null;
                    try
                    {
                        shortcut = shell!.CreateShortcut(link);
                        string target = shortcut.TargetPath;
                        var dir = Path.GetDirectoryName(target);
                        if (!string.IsNullOrEmpty(dir))
                            found.Add(dir);
                    }
                    catch (Exception)
                    {
                    }
                    finally
                    {
                        if (shortcut != null)
                            System.Runtime.InteropServices.Marshal.FinalReleaseComObject(shortcut);
                    }
                }
            }
        }
        catch (Exception)
        {
        }
        finally
        {
            if (shell != null)
                System.Runtime.InteropServices.Marshal.FinalReleaseComObject(shell);
        }
        return found;
    }
}
