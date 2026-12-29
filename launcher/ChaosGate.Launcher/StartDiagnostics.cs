using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Principal;
using Microsoft.Win32;

namespace ChaosGate.Launcher;

/// <summary>What decides whether the Vulkan loader can load the overlay layer into the client, read before each start.</summary>
public sealed record StartFacts(bool Elevated, IReadOnlyList<string> RunAsAdmin, bool LoaderFound, string LoaderVersion, bool LoaderLocal,
                                bool OverlayDll, bool OnlyLauncherAsAdmin = false)
{
    public Version? Loader => StartDiagnostics.ParseLoaderVersion(LoaderVersion);
    public bool LoaderOld => StartDiagnostics.LoaderTooOld(Loader);
}

public static class StartDiagnostics
{
    // First Vulkan-Loader release that reads VK_ADD_LAYER_PATH (commit 46abc7dc, tag v1.3.207).
    public static readonly Version AddLayerPathLoader = new(1, 3, 207);

    public const string AdminText = "The overlay can't load because ChaosGate, the game or the official launcher is set to run as administrator. Turn off 'Run as administrator'.";
    public const string ElevationText = "Windows did not start the game because it or the official launcher is set to run as administrator. Turn off 'Run as administrator' for both.";
    public const string MacText = "On Mac the overlay needs DirectX 12. Set it in Game settings.";
    public const string NoVulkanText = "The overlay can't load because Vulkan isn't installed. Update your graphics driver.";

    private const string LayersKey = @"Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers";
    private const int SecurityMandatoryHighRid = 0x3000;

    /// <summary>Whether a compatibility-layer value (e.g. "~ RUNASADMIN WIN8RTM", "~ RUNASHIGHEST") asks for elevation.</summary>
    public static bool HasRunAsAdmin(string? layers) =>
        !string.IsNullOrEmpty(layers)
        && layers.Split((char[]?)null, StringSplitOptions.RemoveEmptyEntries)
                 .Select(t => t.TrimStart('~', '$'))
                 .Any(t => t.Equals("RUNASADMIN", StringComparison.OrdinalIgnoreCase)
                           || t.Equals("RUNASHIGHEST", StringComparison.OrdinalIgnoreCase));

    /// <summary>File names of the targets an AppCompatFlags\Layers entry marks to run as administrator.</summary>
    public static List<string> RunAsAdminNames(IEnumerable<KeyValuePair<string, string?>> entries, IEnumerable<string> targets)
    {
        var marked = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var e in entries)
            if (HasRunAsAdmin(e.Value) && Normal(e.Key) is { } p)
                marked.Add(p);
        var names = new List<string>();
        foreach (var t in targets)
            if (Normal(t) is { } p && marked.Contains(p) && !names.Contains(Path.GetFileName(p), StringComparer.OrdinalIgnoreCase))
                names.Add(Path.GetFileName(p));
        return names;
    }

    /// <summary>Major.minor.patch of a vulkan-1.dll file version; null for a missing, unreadable or developer build.</summary>
    public static Version? ParseLoaderVersion(string? fileVersion)
    {
        if (string.IsNullOrWhiteSpace(fileVersion))
            return null;
        var parts = fileVersion.Trim().Split(' ')[0].Split('.');
        if (parts.Length < 3 || !int.TryParse(parts[0], out var a) || !int.TryParse(parts[1], out var b) || !int.TryParse(parts[2], out var c)
            || a < 0 || b < 0 || c < 0)
            return null;
        // Loaders built without BUILD_DLL_VERSIONINFO carry this placeholder.
        if (a == 1 && b == 0 && c == 1111)
            return null;
        return new Version(a, b, c);
    }

    public static bool LoaderTooOld(Version? v) => v != null && v < AddLayerPathLoader;

    /// <summary>The status-line warning for a Vulkan start with the overlay on, or null. direct: without the official launcher.</summary>
    public static string? Warning(StartFacts f, bool direct = false) => Warning(f, direct, WineMode.IsWine, WineMode.OnMac);

    public static string? Warning(StartFacts f, bool direct, bool wine, bool mac)
    {
        if (mac)
            return MacText;
        // Wine reports every process as elevated and ships its own vulkan-1.dll as version 1.0.0.
        if (wine)
            return null;
        if (f.Elevated || (f.RunAsAdmin.Count > 0 && !(direct && f.OnlyLauncherAsAdmin)))
            return AdminText;
        if (!f.LoaderFound)
            return NoVulkanText;
        if (f.LoaderOld)
            return $"Vulkan {f.Loader} is old. If the overlay doesn't open, update your graphics driver.";
        return null;
    }

    /// <summary>One launcher-log line per start; names only, no paths.</summary>
    public static string Describe(StartFacts f, bool direct, string renderer, string overlay, IEnumerable<string> envSet,
                                  IEnumerable<string> inherited)
    {
        var set = string.Join(",", envSet);
        var had = string.Join(",", inherited);
        return $"start: route={(direct ? "direct" : "official")} renderer={(renderer.Length == 0 ? "default" : renderer)} overlay={overlay}"
               + $" overlay-dll={(f.OverlayDll ? "present" : "missing")} elevated={(f.Elevated ? "yes" : "no")}"
               + $" run-as-admin={(f.RunAsAdmin.Count == 0 ? "none" : string.Join(",", f.RunAsAdmin))}"
               + $" vulkan-1.dll={(f.LoaderFound ? (f.LoaderVersion.Length == 0 ? "unknown" : f.LoaderVersion) + (f.LoaderLocal ? " (game folder)" : " (System32)") : "missing")}"
               + $" env={(set.Length == 0 ? "none" : set)}" + (had.Length == 0 ? "" : " inherited=" + had)
               + (WineMode.IsWine ? " wine=" + (WineMode.HostSystem.Length == 0 ? "unknown" : WineMode.HostSystem) : "");
    }

    /// <summary>Renderer and loader variables already set in ChaosGate's own environment, which the client inherits.</summary>
    public static List<string> InheritedLoaderVariables()
    {
        string[] names = { "VK_ADD_LAYER_PATH", "VK_LAYER_PATH", "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_DISABLE",
                           "VK_LOADER_DISABLE_INST_EXT_FILTER", "WGPU_BACKEND" };
        return names.Where(n => !string.IsNullOrEmpty(Environment.GetEnvironmentVariable(n))).ToList();
    }

    public static StartFacts Collect(GameInstall install)
    {
        var targets = new List<string>();
        if (install.Client.Length > 0)
            targets.Add(install.Client);
        var layers = CompatLayers();
        var clientAsAdmin = RunAsAdminNames(layers, targets).Count > 0;
        if (install.HasOfficialLauncher)
            targets.Add(install.OfficialLauncher);
        var marked = RunAsAdminNames(layers, targets);
        var (found, version, local) = FindLoader(install.Client);
        return new StartFacts(IsHighIntegrity(), marked, found, version, local, GameLauncher.OverlayFilesPresent, marked.Count > 0 && !clientAsAdmin);
    }

    // LoadLibrary("vulkan-1.dll") from the client looks in the client's folder before System32.
    private static (bool Found, string Version, bool Local) FindLoader(string client)
    {
        var dir = client.Length == 0 ? null : Path.GetDirectoryName(client);
        var local = dir == null ? null : Path.Combine(dir, "vulkan-1.dll");
        var path = local != null && File.Exists(local) ? local : Path.Combine(Environment.SystemDirectory, "vulkan-1.dll");
        if (!File.Exists(path))
            return (false, "", false);
        string version;
        try { version = FileVersionInfo.GetVersionInfo(path).FileVersion ?? ""; }
        catch (Exception) { version = ""; }
        return (true, version, path == local);
    }

    private static List<KeyValuePair<string, string?>> CompatLayers()
    {
        var all = new List<KeyValuePair<string, string?>>();
        void Read(RegistryKey? root)
        {
            try
            {
                using var key = root?.OpenSubKey(LayersKey);
                if (key == null)
                    return;
                foreach (var name in key.GetValueNames())
                    all.Add(new(name, key.GetValue(name) as string));
            }
            catch (Exception) { }
        }
        Read(Registry.CurrentUser);
        try
        {
            using var hklm = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
            Read(hklm);
        }
        catch (Exception) { }
        return all;
    }

    // The loader's own test (loader_environment.c is_high_integrity): integrity level HIGH or above ignores the layer paths.
    // The client inherits ChaosGate's integrity level.
    public static bool IsHighIntegrity()
    {
        try
        {
            using var id = WindowsIdentity.GetCurrent();
            GetTokenInformation(id.Token, TokenIntegrityLevel, IntPtr.Zero, 0, out var size);
            if (size == 0)
                return false;
            var buf = Marshal.AllocHGlobal((int)size);
            try
            {
                if (!GetTokenInformation(id.Token, TokenIntegrityLevel, buf, size, out _))
                    return false;
                var sid = new SecurityIdentifier(Marshal.ReadIntPtr(buf));
                var parts = sid.Value.Split('-');
                return int.TryParse(parts[^1], out var rid) && rid >= SecurityMandatoryHighRid;
            }
            finally
            {
                Marshal.FreeHGlobal(buf);
            }
        }
        catch (Exception)
        {
            return false;
        }
    }

    private static string? Normal(string path)
    {
        try { return Path.GetFullPath(path); }
        catch (Exception) { return null; }
    }

    private const int TokenIntegrityLevel = 25;

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool GetTokenInformation(IntPtr token, int infoClass, IntPtr info, uint length, out uint returned);
}
