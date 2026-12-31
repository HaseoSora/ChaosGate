using System.Diagnostics;

namespace ChaosGate.Launcher;

// Client and command line the official launcher would use, as the bridge reported them after an update.
public sealed record OfficialLaunch(string Client, string Sha256, string Arguments);

public static class GameLauncher
{
    public const string LayerName = "VK_LAYER_CHAOSGATE_overlay";
    public const string LayerManifest = "VkLayer_chaosgate_overlay.json";
    public const string LayerLibrary = "chaosgate_overlay.dll";

    public static bool OverlayFilesPresent =>
        File.Exists(Path.Combine(LauncherSettings.OverlayDir, LayerManifest))
        && File.Exists(Path.Combine(LauncherSettings.OverlayDir, LayerLibrary));

    // The official launcher doesn't shell-execute the client, so the client inherits this environment.
    // layerPath: also set VK_LAYER_PATH, for loaders older than VK_ADD_LAYER_PATH. envSet receives the names set.
    public static Process StartThroughOfficialLauncher(GameInstall install, bool overlay, bool autoLogin, bool layerPath = false,
                                                       List<string>? envSet = null, bool autoDx12 = false)
    {
        if (!install.HasOfficialLauncher)
            throw new IOException("Official launcher not found.");

        var psi = new ProcessStartInfo(install.OfficialLauncher)
        {
            WorkingDirectory = install.Root,
            UseShellExecute = false,
        };
        ApplyEnvironment(psi, install, overlay, autoLogin, layerPath, envSet, autoDx12);
        return Process.Start(psi) ?? throw new IOException("Official launcher did not start.");
    }

    // Same command line, working directory and update lock as the official launcher's public launch.
    // install must come from GameInstall.Load just before this call.
    public static Process StartDirect(GameInstall install, bool overlay, bool autoLogin, OfficialLaunch? official = null,
                                      bool layerPath = false, List<string>? envSet = null, bool autoDx12 = false)
    {
        if (!install.CanLaunchWith(official))
            throw new IOException("The game files changed since the last update check. Press Play again.");

        var clientDir = Path.GetDirectoryName(install.Client)!;
        var psi = new ProcessStartInfo(install.Client)
        {
            WorkingDirectory = clientDir,
            UseShellExecute = false,
            Arguments = official?.Arguments ?? "--connect " + Quote(install.Endpoint),
        };
        if (install.IsoDirectory.Length > 0)
        {
            if (!Directory.Exists(install.IsoDirectory) && !File.Exists(install.IsoDirectory))
                throw new IOException("The ISO was not found. Set its folder in Game settings, under ISO.");
            psi.Arguments += " --iso " + Quote(install.IsoDirectory);
        }
        if (overlay)
        {
            var extra = Plugins.LaunchArguments();
            if (extra.Length > 0)
                psi.Arguments += " " + extra;
        }
        ApplyDisplay(psi, install.Display);
        ApplyEnvironment(psi, install, overlay, autoLogin, layerPath, envSet, autoDx12);

        var lockPath = Path.Combine(clientDir, ".grunty");
        FileStream gate;
        try
        {
            gate = new FileStream(lockPath, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        }
        catch (IOException)
        {
            throw new IOException("The official launcher is busy (update or launch in progress).");
        }
        using (gate)
        {
            File.SetAttributes(lockPath, File.GetAttributes(lockPath) | FileAttributes.Hidden);
            return Process.Start(psi) ?? throw new IOException("The game did not start.");
        }
    }

    // Public and PTR clients read the same controller, so either one counts as a running game.
    internal static readonly string[] KnownClients = { "Epitaph", "Epitaph PTR", "Re-Fragment", "Re-Fragment PTR" };

    /// <summary>Loads the overlay into the DX12 client once its window is up; pid when the launcher started it. Without one
    /// it waits only while the official launcher runs.</summary>
    public static Task<InjectResult> InjectDx12Async(GameInstall install, int? pid, DateTime startedUtc, CancellationToken stop,
                                                       bool autoDx12 = false) =>
        Dx12Loader.RunAsync(install.DataDir, ClientNames(install.Client), pid, startedUtc,
                            Path.Combine(LauncherSettings.OverlayDir, LayerLibrary), settingsPath: install.SettingsPath,
                            officialLauncher: pid == null ? Path.GetFileNameWithoutExtension(install.OfficialLauncher) : null, stop: stop, auto: autoDx12);

    /// <summary>Process names that count as a running game: the configured client plus the known ones.</summary>
    public static string[] ClientNames(string client)
    {
        var configured = client.Length == 0 ? "" : Path.GetFileNameWithoutExtension(client);
        return KnownClients.Prepend(configured).Where(n => n.Length > 0).Distinct(StringComparer.OrdinalIgnoreCase).ToArray();
    }

    public static Process[] FindRunningClients(GameInstall install)
    {
        var names = ClientNames(install.Client);
        var found = new List<Process>();
        foreach (var p in Process.GetProcesses())
            if (names.Contains(p.ProcessName, StringComparer.OrdinalIgnoreCase))
                found.Add(p);
            else
                p.Dispose();
        return found.ToArray();
    }

    // Keeps the processes that are still running and disposes the rest; a process that cannot be queried is dropped.
    public static Process[] StillRunning(Process[] watched)
    {
        if (watched.Length == 0)
            return watched;
        var alive = new List<Process>(watched.Length);
        foreach (var p in watched)
        {
            bool keep;
            try { keep = !p.HasExited; }
            catch (Exception) { keep = false; }
            if (keep)
                alive.Add(p);
            else
                p.Dispose();
        }
        return alive.Count == watched.Length ? watched : alive.ToArray();
    }

    // The screen chosen in Game settings; the official launcher passes it the same way.
    public static void ApplyDisplay(ProcessStartInfo psi, string display)
    {
        if (display.Length > 0)
            psi.Environment["REFRAGMENTED_DISPLAY"] = display;
        else
            psi.Environment.Remove("REFRAGMENTED_DISPLAY");
    }

    private static void ApplyEnvironment(ProcessStartInfo psi, GameInstall install, bool overlay, bool autoLogin, bool layerPath = false,
                                         List<string>? envSet = null, bool autoDx12 = false)
    {
        var env = psi.Environment;
        void Set(string name, string value)
        {
            env[name] = value;
            envSet?.Add(name);
        }
        Set("CHAOSGATE_HOME", LauncherSettings.HomeDir);
        Set("CHAOSGATE_CLIENT", install.Client);
        Set("CHAOSGATE_AUTO_LOGIN", autoLogin ? "1" : "0");
        // An inherited value would start the DX12 entry in a Vulkan start or with the overlay off.
        env.Remove("CHAOSGATE_RENDERER");
        if (!overlay)
            return;
        Directory.CreateDirectory(LauncherSettings.HomeDir);
        if (install.IsDx12 || autoDx12)
        {
            Set("CHAOSGATE_RENDERER", "dx12");
            return;
        }
        Set("VK_ADD_LAYER_PATH", Prepend(LauncherSettings.OverlayDir, env.TryGetValue("VK_ADD_LAYER_PATH", out var p) ? p : null));
        // Replaces the loader's explicit-layer search for this process: explicit layers found only through the registry are
        // not found while it is set. Only for loaders that ignore VK_ADD_LAYER_PATH.
        if (layerPath)
            Set("VK_LAYER_PATH", Prepend(LauncherSettings.OverlayDir, env.TryGetValue("VK_LAYER_PATH", out var lp) ? lp : null));
        Set("VK_INSTANCE_LAYERS", Prepend(LayerName, env.TryGetValue("VK_INSTANCE_LAYERS", out var l) ? l : null));
    }

    private static string Prepend(string value, string? existing) =>
        string.IsNullOrEmpty(existing) ? value : value + Path.PathSeparator + existing;

    // Always quoted, like the official launcher; a quote inside is escaped by the usual command-line rules.
    public static string Quote(string s)
    {
        s = s.TrimEnd('\\');
        var sb = new System.Text.StringBuilder("\"");
        var slashes = 0;
        foreach (var c in s)
        {
            if (c == '\\')
            {
                slashes++;
                continue;
            }
            sb.Append('\\', c == '"' ? slashes * 2 + 1 : slashes);
            slashes = 0;
            sb.Append(c);
        }
        sb.Append('\\', slashes);
        return sb.Append('"').ToString();
    }
}
