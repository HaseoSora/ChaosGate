using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32;

namespace ChaosGate.Launcher;

// Wine's own vulkan-1.dll loads no Windows layers, so the client gets the Khronos loader from the prefix's system32.
// Wine reports every process as elevated, so the loader reads the layer from HKLM only.
public static class WineMode
{
    public const string UndoArg = "--wine-undo";
    private const string LayerKey = @"Software\Khronos\Vulkan\ExplicitLayers";
    private const string ManifestName = "VkLayer_chaosgate_overlay.json";

    public static string Version { get; } = NtdllText("wine_get_version") ?? "";
    public static string Build { get; } = NtdllText("wine_get_build_id") ?? "";
    public static bool IsWine => Version.Length > 0;
    public static string HostSystem { get; } = Host().System;
    public static string HostRelease { get; } = Host().Release;
    public static bool OnLinux => IsWine && HostSystem.Equals("Linux", StringComparison.OrdinalIgnoreCase);
    public static bool OnMac => IsWine && HostSystem.Equals("Darwin", StringComparison.OrdinalIgnoreCase);

    public static string ShippedLoader => Path.Combine(LauncherSettings.AppDir, "wine", "vulkan-1.dll");
    private static string SystemLoader => Path.Combine(Environment.SystemDirectory, "vulkan-1.dll");
    private static string Manifest => Path.Combine(LauncherSettings.OverlayDir, ManifestName);
    // Inside the prefix, so a moved ChaosGate folder or one shared by two prefixes keeps each prefix's own record.
    private static string StateDir =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ChaosGate", "wine");
    private static string Backup => Path.Combine(StateDir, "vulkan-1.wine.dll");
    private static string StateFile => Path.Combine(StateDir, "state.txt");

    public readonly record struct Result(bool Ok, string Text);

    private sealed class State
    {
        public bool Recorded;
        public bool HadLoader;
        public string BackupHash = "";
        public readonly HashSet<string> Exes = new(StringComparer.OrdinalIgnoreCase);

        public static State Load()
        {
            var st = new State();
            if (!File.Exists(StateFile))
                return st;
            foreach (var line in File.ReadAllLines(StateFile))
            {
                var eq = line.IndexOf('=');
                if (eq < 0)
                    continue;
                var (key, value) = (line[..eq], line[(eq + 1)..]);
                switch (key)
                {
                    case "had-loader": st.Recorded = true; st.HadLoader = value == "1"; break;
                    case "backup-sha256": st.BackupHash = value; break;
                    case "exe": if (value.Length > 0) st.Exes.Add(value); break;
                }
            }
            return st;
        }

        public void Save()
        {
            Directory.CreateDirectory(StateDir);
            var lines = new List<string>();
            if (Recorded)
            {
                lines.Add("had-loader=" + (HadLoader ? "1" : "0"));
                lines.Add("backup-sha256=" + BackupHash);
            }
            lines.AddRange(Exes.Select(e => "exe=" + e));
            ReplaceFile(StateFile, tmp => File.WriteAllLines(tmp, lines));
        }
    }

    /// <summary>Sets up the prefix for a Vulkan start with the overlay.</summary>
    public static Result Prepare(string client)
    {
        if (!OnLinux)
            return new(true, "");
        if (!File.Exists(ShippedLoader))
            return new(false, "wine\\vulkan-1.dll is missing from the ChaosGate folder");
        try
        {
            var steps = new List<string>();
            var st = State.Load();
            var ours = Hash(ShippedLoader);
            var current = File.Exists(SystemLoader) ? Hash(SystemLoader) : null;
            if (current != ours)
            {
                // A Proton update copies Wine's file back; the first copy replaced stays the one to restore.
                if (!st.Recorded)
                {
                    st.HadLoader = current != null;
                    if (st.HadLoader)
                    {
                        Directory.CreateDirectory(StateDir);
                        ReplaceFile(Backup, tmp => File.Copy(SystemLoader, tmp, true));
                        st.BackupHash = Hash(Backup);
                    }
                    st.Recorded = true;
                    st.Save();
                }
                ReplaceFile(SystemLoader, tmp => File.Copy(ShippedLoader, tmp, true));
                steps.Add("loader installed");
            }
            var exe = Path.GetFileName(client);
            if (exe.Length > 0)
            {
                if (st.Exes.Add(exe))
                    st.Save();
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
            return new(true, steps.Count == 0 ? "in place" : string.Join(", ", steps));
        }
        catch (Exception ex)
        {
            return new(false, ex.Message);
        }
    }

    /// <summary>Puts back what Prepare changed in this prefix and says what could not be put back.</summary>
    public static string Undo(string client)
    {
        if (!IsWine)
            return "Not running under Wine, so there is nothing to undo.";
        var done = new List<string>();
        var left = new List<string>();
        try
        {
            var st = State.Load();
            var ours = File.Exists(ShippedLoader) ? Hash(ShippedLoader) : null;
            var current = File.Exists(SystemLoader) ? Hash(SystemLoader) : null;
            var loaderIsOurs = current != null && (ours != null ? current == ours : st.Recorded && current != st.BackupHash);
            if (loaderIsOurs && st.Recorded && !st.HadLoader)
            {
                File.Delete(SystemLoader);
                done.Add("Removed the Khronos vulkan-1.dll.");
            }
            else if (loaderIsOurs && st.Recorded && File.Exists(Backup) && Hash(Backup) == st.BackupHash)
            {
                ReplaceFile(SystemLoader, tmp => File.Copy(Backup, tmp, true));
                done.Add("Put back Wine's vulkan-1.dll.");
            }
            else if (loaderIsOurs)
            {
                left.Add("The Khronos vulkan-1.dll is still installed, because the saved copy of Wine's file is missing or damaged.");
            }
            var exes = new HashSet<string>(st.Exes, StringComparer.OrdinalIgnoreCase);
            if (Path.GetFileName(client).Length > 0)
                exes.Add(Path.GetFileName(client));
            foreach (var exe in exes)
                using (var o = Registry.CurrentUser.OpenSubKey($@"Software\Wine\AppDefaults\{exe}\DllOverrides", true))
                    if (o?.GetValue("vulkan-1") != null)
                    {
                        o.DeleteValue("vulkan-1", false);
                        done.Add("Removed the override for " + exe + ".");
                    }
            using (var k = Registry.LocalMachine.OpenSubKey(LayerKey, true))
                if (k != null)
                    foreach (var name in k.GetValueNames())
                        if (Path.GetFileName(name).Equals(ManifestName, StringComparison.OrdinalIgnoreCase))
                        {
                            k.DeleteValue(name, false);
                            done.Add("Removed the layer entry.");
                        }
            if (left.Count == 0 && Directory.Exists(StateDir))
                Directory.Delete(StateDir, true);
        }
        catch (Exception ex)
        {
            left.Add("Undo stopped: " + ex.Message);
        }
        var text = done.Count == 0 ? "Nothing to undo." : string.Join(" ", done);
        return left.Count == 0 ? text : text + " " + string.Join(" ", left);
    }

    // Written next to the target and renamed over it: a crash leaves no half-written file, and a link is replaced, not
    // written through.
    private static void ReplaceFile(string target, Action<string> write)
    {
        var tmp = target + ".chaosgate-tmp";
        write(tmp);
        File.Move(tmp, target, true);
    }

    private static string Hash(string path)
    {
        using var s = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(s));
    }

    // Null on Windows, which has none of Wine's exports.
    private static string? NtdllText(string export)
    {
        var f = GetProcAddress(GetModuleHandleW("ntdll.dll"), export);
        return f == IntPtr.Zero ? null : Marshal.PtrToStringAnsi(Marshal.GetDelegateForFunctionPointer<GetTextFn>(f)());
    }

    private static (string System, string Release) Host()
    {
        var f = GetProcAddress(GetModuleHandleW("ntdll.dll"), "wine_get_host_version");
        if (f == IntPtr.Zero)
            return ("", "");
        Marshal.GetDelegateForFunctionPointer<GetHostVersionFn>(f)(out var system, out var release);
        return (Marshal.PtrToStringAnsi(system) ?? "", Marshal.PtrToStringAnsi(release) ?? "");
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate IntPtr GetTextFn();

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void GetHostVersionFn(out IntPtr sysname, out IntPtr release);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandleW(string name);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, BestFitMapping = false)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);
}
