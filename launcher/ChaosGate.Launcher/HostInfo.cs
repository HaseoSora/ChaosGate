using System.Runtime.InteropServices;
using Microsoft.Win32;

namespace ChaosGate.Launcher;

/// <summary>The system in one line for the launcher log: names and versions, no paths.</summary>
public static class HostInfo
{
    public static string Describe()
    {
        try
        {
            var version = Environment.OSVersion.Version;
            var os = WineMode.IsWine
                ? Wine(WineMode.Version, WineMode.Build, WineMode.HostSystem, WineMode.HostRelease, version.ToString(3), Environment.GetEnvironmentVariable)
                : Windows(version.ToString(3), version.Build, DisplayVersion());
            var (own, pc) = (RuntimeInformation.ProcessArchitecture, RuntimeInformation.OSArchitecture);
            return $"{os}, {(own == pc ? "" : own + " on ")}{pc}, .NET {Environment.Version}";
        }
        catch (Exception ex)
        {
            return "system unknown, " + ex.Message;
        }
    }

    public static string Windows(string version, int build, string display) =>
        // Windows 11 still calls itself 10.
        $"Windows {(build >= 22000 ? "11" : version.Split('.')[0])}{(display.Length == 0 ? "" : " " + display)} ({version})";

    public static string Wine(string version, string build, string system, string release, string windows, Func<string, string?> env)
    {
        var parts = new List<string>();
        // Steam lists the Proton it started first.
        if (Name(env("STEAM_COMPAT_TOOL_PATHS")?.Split(':')[0]) is { } tool)
            parts.Add(tool);
        if (env("CX_ROOT") != null || env("CX_BOTTLE") != null)
            parts.Add("CrossOver");
        if (Name(env("FLATPAK_ID")) is { } app)
            parts.Add("Flatpak " + app);
        build = build.StartsWith("wine-", StringComparison.Ordinal) ? build[5..] : build;
        parts.Add("Wine " + version + (build.Length == 0 || build == version ? "" : ", build " + build));
        parts.Add((system == "Darwin" ? "macOS, Darwin" : system.Length == 0 ? "unknown system" : system) + (release.Length == 0 ? "" : " " + release));
        parts.Add("as Windows " + windows);
        return string.Join(", ", parts);
    }

    private static string? Name(string? path)
    {
        var name = new string((path ?? "").TrimEnd('/').Split('/')[^1].Where(c => c is >= ' ' and <= '~').Take(60).ToArray()).Trim();
        return name.Length == 0 ? null : name;
    }

    private static string DisplayVersion()
    {
        try
        {
            using var key = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\Microsoft\Windows NT\CurrentVersion");
            return key?.GetValue("DisplayVersion") as string ?? "";
        }
        catch (Exception)
        {
            return "";
        }
    }
}
