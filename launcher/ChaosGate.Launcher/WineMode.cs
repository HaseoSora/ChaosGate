using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32;

namespace ChaosGate.Launcher;

// Under Wine on Linux the game's Vulkan goes through Wine's own vulkan-1.dll, which loads no Windows layers. The Khronos
// loader in the prefix's system32, an override for the client only and an HKLM layer entry make the overlay load.
// Wine reports every process as elevated, so the loader ignores the layer path variables and the HKCU hive.
public static class WineMode
{
    public const string UndoArg = "--wine-undo";
    private const string LayerKey = @"Software\Khronos\Vulkan\ExplicitLayers";
    private const string ManifestName = "VkLayer_chaosgate_overlay.json";

    public static bool IsWine { get; } = WineVersion() != null;
    public static string HostSystem { get; } = IsWine ? HostSysname() : "";
    public static bool OnLinux => IsWine && HostSystem.Equals("Linux", StringComparison.OrdinalIgnoreCase);

    public static string ShippedLoader => Path.Combine(LauncherSettings.AppDir, "wine", "vulkan-1.dll");
    private static string SystemLoader => Path.Combine(Environment.SystemDirectory, "vulkan-1.dll");
    private static string Backup => Path.Combine(LauncherSettings.HomeDir, "wine", "vulkan-1.wine.dll");
    private static string Manifest => Path.Combine(LauncherSettings.OverlayDir, ManifestName);

    /// <summary>Sets up the prefix for a Vulkan start with the overlay; returns a launcher-log line.</summary>
    public static string Prepare(string client)
    {
        if (!OnLinux)
            return "";
        if (!File.Exists(ShippedLoader))
            return "wine: wine\\vulkan-1.dll missing; the Vulkan overlay will not load";
        try
        {
            var steps = new List<string>();
            var ours = Hash(ShippedLoader);
            if (!File.Exists(SystemLoader) || Hash(SystemLoader) != ours)
            {
                // A Proton update copies Wine's file back; keep the first copy we replaced.
                if (File.Exists(SystemLoader) && !File.Exists(Backup))
                {
                    Directory.CreateDirectory(Path.GetDirectoryName(Backup)!);
                    File.Copy(SystemLoader, Backup);
                }
                File.Copy(ShippedLoader, SystemLoader, true);
                steps.Add("loader installed");
            }
            var exe = Path.GetFileName(client);
            if (exe.Length > 0)
            {
                using var o = Registry.CurrentUser.CreateSubKey($@"Software\Wine\AppDefaults\{exe}\DllOverrides");
                if (o.GetValue("vulkan-1") as string != "native,builtin")
                {
                    o.SetValue("vulkan-1", "native,builtin");
                    steps.Add("override set for " + exe);
                }
            }
            using (var k = Registry.LocalMachine.CreateSubKey(LayerKey))
            {
                foreach (var name in k.GetValueNames())
                    if (Path.GetFileName(name).Equals(ManifestName, StringComparison.OrdinalIgnoreCase)
                        && !name.Equals(Manifest, StringComparison.OrdinalIgnoreCase))
                        k.DeleteValue(name, false);
                if (k.GetValue(Manifest) is not int)
                {
                    k.SetValue(Manifest, 0, RegistryValueKind.DWord);
                    steps.Add("layer registered");
                }
            }
            return "wine: Linux Vulkan setup " + (steps.Count == 0 ? "in place" : string.Join(", ", steps));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or System.Security.SecurityException)
        {
            return "wine: Linux Vulkan setup failed: " + ex.Message;
        }
    }

    /// <summary>Puts Wine's loader back and removes the override and the layer entry.</summary>
    public static string Undo(string client)
    {
        if (!IsWine)
            return "Not running under Wine; nothing to undo.";
        var done = new List<string>();
        try
        {
            if (File.Exists(Backup))
            {
                File.Copy(Backup, SystemLoader, true);
                File.Delete(Backup);
                done.Add("Wine's vulkan-1.dll restored");
            }
            var exe = Path.GetFileName(client);
            if (exe.Length > 0)
                using (var o = Registry.CurrentUser.OpenSubKey($@"Software\Wine\AppDefaults\{exe}\DllOverrides", true))
                    if (o?.GetValue("vulkan-1") != null)
                    {
                        o.DeleteValue("vulkan-1", false);
                        done.Add("override removed");
                    }
            using (var k = Registry.LocalMachine.OpenSubKey(LayerKey, true))
                if (k != null)
                    foreach (var name in k.GetValueNames())
                        if (Path.GetFileName(name).Equals(ManifestName, StringComparison.OrdinalIgnoreCase))
                        {
                            k.DeleteValue(name, false);
                            done.Add("layer entry removed");
                        }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or System.Security.SecurityException)
        {
            return "Undo stopped: " + ex.Message;
        }
        return done.Count == 0 ? "Nothing to undo." : string.Join(", ", done) + ".";
    }

    private static string Hash(string path)
    {
        using var s = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(s));
    }

    private static string? WineVersion()
    {
        var ntdll = GetModuleHandleW("ntdll.dll");
        if (ntdll == IntPtr.Zero)
            return null;
        var f = GetProcAddress(ntdll, "wine_get_version");
        return f == IntPtr.Zero ? null : Marshal.PtrToStringAnsi(Marshal.GetDelegateForFunctionPointer<GetVersionFn>(f)());
    }

    private static string HostSysname()
    {
        var f = GetProcAddress(GetModuleHandleW("ntdll.dll"), "wine_get_host_version");
        if (f == IntPtr.Zero)
            return "";
        Marshal.GetDelegateForFunctionPointer<GetHostVersionFn>(f)(out var sys, out _);
        return Marshal.PtrToStringAnsi(sys) ?? "";
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate IntPtr GetVersionFn();

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void GetHostVersionFn(out IntPtr sysname, out IntPtr release);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandleW(string name);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, BestFitMapping = false)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);
}
