using System.Text.Json;

namespace ChaosGate.Launcher;

public sealed class LauncherSettings
{
    // Set when launcher.json exists but could not be read; saving then would replace it with defaults.
    [System.Text.Json.Serialization.JsonIgnore]
    public bool Unreadable { get; private set; }

    public const string UnreadableText = "Settings could not be read. Changes are not saved this time.";
    public const string ReadOnlyText = "ChaosGate can't save in its folder. Close it and move the folder, for example to C:\\Games.";

    public string InstallRoot { get; set; } = "";
    public bool OverlayEnabled { get; set; } = true;
    public bool CloseAfterLaunch { get; set; }
    public bool AutoLogin { get; set; } = true;
    public bool NoticeSeen { get; set; }
    /// <summary>The game crashed with the overlay on; the next start asks once about the plugins.</summary>
    public bool AskAfterCrash { get; set; }
    /// <summary>Start of a game with the overlay that still ran when ChaosGate closed.</summary>
    public DateTime? UnwatchedSince { get; set; }
    public bool UpdateCheck { get; set; } = true;
    public bool UpdateBeta { get; set; }
    public int? WindowX { get; set; }
    public int? WindowY { get; set; }

    public static string AppDir => AppContext.BaseDirectory;
    public static string HomeDir { get; } = HomeFor(AppDir);
    private static bool? _readOnly;
    /// <summary>The data folder refuses new files. Looked up once per start.</summary>
    public static bool ReadOnly => _readOnly ??= WriteRefused(HomeDir);
    public static string OverlayDir => Path.Combine(AppDir, "overlay");
    public static string LogDir => Path.Combine(HomeDir, "logs");
    private static string FilePath => Path.Combine(HomeDir, "launcher.json");

    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };

    // Portable unless the exe folder is read-only, e.g. under Program Files.
    public static string HomeFor(string appDir)
    {
        var portable = Path.Combine(appDir, "data");
        if (Directory.Exists(portable) || AppUpdater.CanWrite(appDir))
            return portable;
        return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "ChaosGate");
    }

    // Only a refusal counts, not a full disk or a busy scanner.
    public static bool WriteRefused(string dir)
    {
        const int writeProtected = unchecked((int)0x80070013);
        for (var attempt = 0; attempt < 3; attempt++)
        {
            try
            {
                using var f = new FileStream(Path.Combine(dir, ".write-test-" + Guid.NewGuid().ToString("N")[..8]), FileMode.CreateNew, FileAccess.Write,
                    FileShare.Read | FileShare.Delete, 1, FileOptions.DeleteOnClose);
                return false;
            }
            catch (Exception ex) when (ex is UnauthorizedAccessException || ex.HResult == writeProtected)
            {
                Thread.Sleep(50);
            }
            catch (IOException)
            {
                return false;
            }
        }
        return true;
    }

    public static LauncherSettings Load()
    {
        try
        {
            if (File.Exists(FilePath))
                return JsonSerializer.Deserialize<LauncherSettings>(ReadWithRetry(FilePath)) ?? new LauncherSettings();
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Program.Log("launcher.json could not be read, settings will not be saved this session: " + ex.Message);
            return new LauncherSettings { Unreadable = true };
        }
        catch (Exception ex)
        {
            // Kept so the next save does not lose the old install path and options.
            Program.Log("launcher.json unreadable, using defaults: " + ex.Message);
            try { File.Copy(FilePath, FilePath + ".bad", true); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
        return new LauncherSettings();
    }

    // A virus scanner or a cloud sync can hold the file for a moment; waits up to a second.
    private static string ReadWithRetry(string path)
    {
        for (var tries = 10; ; tries--)
            try
            {
                return File.ReadAllText(path);
            }
            catch (Exception ex) when (tries > 0 && ex is (IOException or UnauthorizedAccessException))
            {
                Thread.Sleep(100);
            }
    }

    public void Save()
    {
        if (Unreadable)
            return;
        Directory.CreateDirectory(HomeDir);
        var tmp = FilePath + ".tmp";
        File.WriteAllText(tmp, JsonSerializer.Serialize(this, JsonOptions));
        File.Move(tmp, FilePath, overwrite: true);
    }
}
