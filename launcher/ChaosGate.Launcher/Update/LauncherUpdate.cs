using System.Diagnostics;
using System.Reflection;

namespace ChaosGate.Launcher;

internal static class LauncherUpdate
{
    public const string UpdatedArg = "--updated";
    public const string RestoredArg = "--restored";
    public const string RestoredAgainArg = "--restored-again";

    // Set when start-up recovery could not put the files back; updating stays blocked until Repair succeeds.
    public static string? RecoveryError { get; set; }

    public static string Version { get; } = AppReleases.VersionText(typeof(LauncherUpdate).Assembly.GetName().Version);

    // Only packages made by publish.ps1 -Package/-ReleaseApp carry this mark; local builds never update themselves.
    public static bool OfficialBuild { get; } = typeof(LauncherUpdate).Assembly.GetCustomAttributes<AssemblyMetadataAttribute>()
        .Any(a => a.Key == "ChaosGateBuild" && a.Value == "public");

    public static AppUpdater Create()
    {
        RemoteHttp.UserAgentVersion = Version;
        var updater = new AppUpdater(LauncherSettings.AppDir, LauncherSettings.HomeDir, Version, OfficialKeys.Ed25519, OfficialBuild, Program.Log);
#if CHAOSGATE_TEST
        if (Environment.GetEnvironmentVariable("CHAOSGATE_TEST_RELEASE_URL") is { Length: > 0 } testUrl)
            updater.ReleaseUrl = testUrl;
#endif
        return updater;
    }

    /// <summary>True when ChaosGate.dll on disk is another version than the running one. Unreadable counts as the same.</summary>
    public static bool DiskVersionDiffers()
    {
        try
        {
            var disk = AssemblyName.GetAssemblyName(Path.Combine(LauncherSettings.AppDir, "ChaosGate.dll")).Version;
            return disk != null && AppReleases.VersionText(disk) != Version;
        }
        catch (Exception ex)
        {
            Program.Log("version on disk unreadable: " + ex.Message);
            return false;
        }
    }

    public const string ExeName = AppUpdater.ExeName, LegacyExeName = AppUpdater.LegacyExeName;

    public static string LauncherExe
    {
        get
        {
            var named = Path.Combine(LauncherSettings.AppDir, ExeName);
            return File.Exists(named) ? named : Path.Combine(LauncherSettings.AppDir, LegacyExeName);
        }
    }

    public static Process? StartLauncher(string arg)
    {
        var exe = LauncherExe;
        var psi = new ProcessStartInfo(exe) { UseShellExecute = false, WorkingDirectory = LauncherSettings.AppDir };
        psi.ArgumentList.Add(arg);
        return Process.Start(psi);
    }
}
