using System.Text.Encodings.Web;
using System.Text.Json;

namespace ChaosGate;

/// <summary>Each profile's theme and copy of its plugins' config.json, in data\profile-settings.json. Render thread, except Load.</summary>
internal static class ProfileSettings
{
    private const long MaxBytes = 4 << 20;
    // Stands among the plugin names. Not a valid one, so no plugin can have it.
    private const string ThemeKey = "ChaosGate theme";
    private static readonly JsonSerializerOptions Options = new(Json.Options) { Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping };

    // Profile, plugin, text of config.json. The text is null when the plugin had no such file and ran on its defaults.
    private static Dictionary<string, Dictionary<string, string?>> _saved = new(StringComparer.OrdinalIgnoreCase);
    // Settings for plugins whose old copy still runs; that copy may save its own once more while it stops.
    private static readonly Dictionary<string, string?> Waiting = new(StringComparer.OrdinalIgnoreCase);
    // Set when the file could not be read and no copy of it could be kept; it is then never overwritten this session.
    private static bool _keepFile;

    private static string FilePath => Path.Combine(Host.HomeDir, "profile-settings.json");
    private static string ConfigPath(string plugin) => Path.Combine(Host.ConfigDir(plugin), "config.json");

    public static bool AnyWaiting => Waiting.Count > 0;
    public static string[] WaitingPlugins => Waiting.Keys.ToArray();

    /// <summary>False only while profile-settings.json cannot be opened.</summary>
    public static bool Has(string profile) => _saved.ContainsKey(profile);

    /// <summary>Start worker, before any plugin runs. Settings of profiles that no longer exist are dropped.</summary>
    public static void Load(IReadOnlyDictionary<string, List<string>> profiles)
    {
        _saved = new(StringComparer.OrdinalIgnoreCase);
        _keepFile = false;
        if (File.Exists(FilePath))
            ReadFile(profiles);
        if (!_keepFile)
            AddMissing(profiles);
    }

    private static void ReadFile(IReadOnlyDictionary<string, List<string>> profiles)
    {
        try
        {
            foreach (var (profile, plugins) in SafeFile.Read<Dictionary<string, Dictionary<string, string?>?>>(FilePath))
                if (plugins != null && profiles.ContainsKey(profile))
                {
                    var clean = new Dictionary<string, string?>(StringComparer.OrdinalIgnoreCase);
                    foreach (var (plugin, text) in plugins)
                        if (PluginSignature.ValidName(plugin) || plugin == ThemeKey)
                            clean[plugin] = text;
                    _saved[profile] = clean;
                }
        }
        catch (Exception ex)
        {
            var bad = ex is IOException or UnauthorizedAccessException ? null : PluginFiles.KeepBadCopy(FilePath);
            _keepFile = bad == null;
            Host.Log($"profile-settings.json could not be read, {(bad == null ? "so it is not saved this session" : "the old file is kept as " + Path.GetFileName(bad))}: {ex.Message}");
            Notifications.Add("Profile settings not loaded", bad == null ? "The file could not be read. Changes are not saved this session."
                : $"The file could not be read. It is kept as {Path.GetFileName(bad)}.", NotifyKind.Warning);
        }
    }

    // A profile saved before profiles kept settings or the theme gets the ones in use at this start.
    private static void AddMissing(IReadOnlyDictionary<string, List<string>> profiles)
    {
        var old = profiles.Where(p => !Has(p.Key)).ToList();
        foreach (var (profile, plugins) in old)
            Capture(profile, plugins);
        var themes = 0;
        foreach (var saved in _saved.Values)
            if (saved.TryAdd(ThemeKey, Style.Settings.ThemeText()))
                themes++;
        if (old.Count + themes > 0 && Save())
            Host.Log($"profiles that got the current settings: {old.Count}, only the current theme: {themes}");
    }

    public static bool Save()
    {
        // Without plugins.json the profiles are not known, so the file would lose their settings.
        if (_keepFile || PluginManager.StateKept)
            return false;
        try
        {
            SafeFile.Write(FilePath, JsonSerializer.Serialize(_saved, Options));
            return true;
        }
        catch (Exception ex)
        {
            Host.Log("profile-settings.json could not be saved: " + ex.Message);
            return false;
        }
    }

    /// <summary>Copies the settings the plugins have now into the profile; returns the plugins whose settings could not be read.</summary>
    public static List<string> Capture(string profile, IEnumerable<string> plugins)
    {
        var unread = new List<string>();
        var now = new Dictionary<string, string?>(StringComparer.OrdinalIgnoreCase);
        foreach (var p in plugins.Where(PluginSignature.ValidName))
        {
            if (TryRead(p, out var text))
                now[p] = text;
            else
                unread.Add(p);
        }
        now[ThemeKey] = Style.Settings.ThemeText();
        _saved[profile] = now;
        return unread;
    }

    /// <summary>Takes in settings written since Capture; true when any differ.</summary>
    public static bool CaptureChanges(string profile)
    {
        if (!_saved.TryGetValue(profile, out var saved))
            return false;
        var changed = false;
        foreach (var (p, before) in saved.ToArray())
            if (p != ThemeKey && TryRead(p, out var text) && text != before)
            {
                saved[p] = text;
                changed = true;
            }
        return changed;
    }

    public static void Rename(string from, string to)
    {
        if (_saved.Remove(from, out var settings))
            _saved[to] = settings;
    }

    public static void Remove(string profile) => _saved.Remove(profile);

    /// <summary>The plugins whose settings the profile replaces although no profile holds them.</summary>
    public static List<string> Unsaved(string profile, IEnumerable<string> plugins) =>
        !_saved.TryGetValue(profile, out var saved) ? new List<string>()
            : plugins.Where(p => saved.TryGetValue(p, out var text) && TryRead(p, out var now) && now != null && now != text
                                 && !_saved.Values.Any(s => s.TryGetValue(p, out var other) && other == now)).ToList();

    /// <summary>True when the profile replaces custom theme colours that no profile holds.</summary>
    public static bool LosesColours(string profile) =>
        Style.Settings.CustomText() is { } colours && _saved.TryGetValue(profile, out var saved)
        && saved.GetValueOrDefault(ThemeKey) is { } text && FrameworkSettings.IsCustomText(text)
        && !_saved.Values.Any(s => s.GetValueOrDefault(ThemeKey) == colours);

    public static void RestoreTheme(string profile)
    {
        if (_saved.TryGetValue(profile, out var saved) && saved.GetValueOrDefault(ThemeKey) is { } text)
            Style.Settings.UseTheme(text);
    }

    /// <summary>Writes the plugin's settings from the profile, at once or, while its old copy runs, when that copy has stopped.</summary>
    public static void Restore(string profile, string plugin, bool running)
    {
        if (!_saved.TryGetValue(profile, out var saved) || !saved.TryGetValue(plugin, out var text))
            return;
        Waiting.Remove(plugin);
        if (TryRead(plugin, out var now) && now == text)
            return;
        if (running)
            Waiting[plugin] = text;
        else
            Write(plugin, text);
    }

    /// <summary>The plugin's old copy is gone; writes the settings that waited for it.</summary>
    public static void Stopped(string plugin)
    {
        if (Waiting.Remove(plugin, out var text))
            Write(plugin, text);
    }

    private static bool TryRead(string plugin, out string? text)
    {
        if (Waiting.TryGetValue(plugin, out text))
            return true;
        try
        {
            var file = new FileInfo(ConfigPath(plugin));
            if (!file.Exists)
                return true;
            if (file.Length > MaxBytes)
                throw new IOException($"the file is larger than {MaxBytes >> 20} MB");
            text = File.ReadAllText(file.FullName);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log($"{plugin}: settings not read for a profile: {ex.Message}");
            return false;
        }
    }

    private static void Write(string plugin, string? text)
    {
        try
        {
            var path = ConfigPath(plugin);
            if (text == null)
            {
                if (File.Exists(path))
                    File.Move(path, SafeFile.Backup(path), overwrite: true);
            }
            else
            {
                Directory.CreateDirectory(Host.ConfigDir(plugin));
                SafeFile.Write(path, text);
            }
            Host.Log($"{plugin}: settings taken from the profile");
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Host.Log($"{plugin}: settings from the profile not written: {ex.Message}");
            Notifications.Add("Settings not applied", $"{PluginManager.ShownName(plugin)}: {ex.Message}", NotifyKind.Warning);
        }
    }
}
