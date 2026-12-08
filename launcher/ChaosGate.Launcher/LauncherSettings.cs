using System.Text.Json;

namespace ChaosGate.Launcher;

public sealed class LauncherSettings
{
    public string InstallRoot { get; set; } = "";
    public bool OverlayEnabled { get; set; } = true;
    public bool CloseAfterLaunch { get; set; }
    public bool AutoLogin { get; set; } = true;
    public bool NoticeSeen { get; set; }
    public bool UpdateCheck { get; set; } = true;
    public bool UpdateAuto { get; set; }
    public bool UpdateBeta { get; set; }

    public static string AppDir => AppContext.BaseDirectory;
    public static string HomeDir { get; } = ResolveHome();
    public static string OverlayDir => Path.Combine(AppDir, "overlay");
    public static string LogDir => Path.Combine(HomeDir, "logs");
    private static string FilePath => Path.Combine(HomeDir, "launcher.json");

    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };

    // Portable unless the exe folder is read-only, e.g. under Program Files.
    private static string ResolveHome()
    {
        var portable = Path.Combine(AppDir, "data");
        if (Directory.Exists(portable) || CanWrite(AppDir))
            return portable;
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ChaosGate");
    }

    private static bool CanWrite(string dir)
    {
        try
        {
            var probe = Path.Combine(dir, ".chaosgate-write-test");
            File.WriteAllText(probe, "");
            File.Delete(probe);
            return true;
        }
        catch (Exception)
        {
            return false;
        }
    }

    public static LauncherSettings Load()
    {
        try
        {
            if (File.Exists(FilePath))
                return JsonSerializer.Deserialize<LauncherSettings>(File.ReadAllText(FilePath)) ?? new LauncherSettings();
        }
        catch (Exception)
        {
        }
        return new LauncherSettings();
    }

    public void Save()
    {
        Directory.CreateDirectory(HomeDir);
        var tmp = FilePath + ".tmp";
        File.WriteAllText(tmp, JsonSerializer.Serialize(this, JsonOptions));
        File.Move(tmp, FilePath, overwrite: true);
    }
}
