namespace ChaosGate;

// Profiles: the enabled plugins, their settings and the theme under a name. Render thread.
internal static partial class PluginManager
{
    // Plugins save a changed setting up to a second later, so a saved profile looks at the files once more.
    private const int LateSettingsMs = 1500;
    private static string? _lateProfile;
    private static long _lateAt;

    internal static string ShownName(string plugin) => Entries.TryGetValue(plugin, out var e) ? e.Display.Name : plugin;

    /// <summary>Saves the enabled plugins and their settings; returns what is missing from the profile, or null.</summary>
    public static string? SaveProfile(string name)
    {
        TakeLateSettings();
        var plugins = State.Enabled.ToList();
        State.Profiles[name] = plugins;
        var unread = ProfileSettings.Capture(name, plugins);
        var saved = ProfileSettings.Save();
        SaveState();
        (_lateProfile, _lateAt) = (name, Environment.TickCount64 + LateSettingsMs);
        if (!saved)
            return "The settings could not be saved.";
        return unread.Count == 0 ? null : $"Without the settings of {string.Join(", ", unread.Select(ShownName))}.";
    }

    public static void RenameProfile(string from, string to)
    {
        TakeLateSettings();
        if (!State.Profiles.Remove(from, out var plugins))
            return;
        State.Profiles[to] = plugins;
        ProfileSettings.Rename(from, to);
        ProfileSettings.Save();
        SaveState();
    }

    public static void DeleteProfile(string name)
    {
        TakeLateSettings();
        State.Profiles.Remove(name);
        ProfileSettings.Remove(name);
        ProfileSettings.Save();
        SaveState();
    }

    /// <summary>The profile's plugins whose current settings no profile holds and ApplyProfile replaces.</summary>
    public static List<string> UnsavedSettings(string name)
    {
        TakeLateSettings();
        return !State.Profiles.TryGetValue(name, out var plugins) ? new List<string>()
            : ProfileSettings.Unsaved(name, plugins.Where(p => Entries.TryGetValue(p, out var e) && e.Installed != null));
    }

    // plugins.json and overlay.ini are written once for the whole profile.
    public static void ApplyProfile(string name)
    {
        TakeLateSettings();
        if (!State.Profiles.TryGetValue(name, out var plugins))
            return;
        var list = Entries.Values.Where(x => x.Installed != null)
            .Select(e => (Entry: e, On: plugins.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase))).ToList();
        foreach (var (e, on) in list)
            MarkEnabled(e, on);
        SaveState();
        ProfileSettings.RestoreTheme(name);
        _syncDeferred++;
        try
        {
            foreach (var (e, on) in list)
            {
                if (on)
                    ProfileSettings.Restore(name, e.InternalName, e.Loaded || IsRetiring(e.InternalName));
                ApplyEnabled(e, on);
            }
        }
        finally
        {
            _syncDeferred--;
        }
        SyncTextureSwapLater();
    }

    private static bool IsRetiring(string name) => Retiring.Exists(r => r.Name.Equals(name, StringComparison.OrdinalIgnoreCase));

    private static void TickProfiles()
    {
        if (_lateProfile != null && Environment.TickCount64 >= _lateAt)
            TakeLateSettings();
        if (ProfileSettings.AnyWaiting)
            RestartForSettings();
    }

    private static void TakeLateSettings()
    {
        if (_lateProfile is not { } name)
            return;
        _lateProfile = null;
        if (ProfileSettings.CaptureChanges(name))
            ProfileSettings.Save();
    }

    // The running copy stays until the new one is ready; Finish writes the settings between the two.
    private static void RestartForSettings()
    {
        foreach (var name in ProfileSettings.WaitingPlugins)
        {
            if (IsRetiring(name) || Copies.ContainsKey(name))
                continue;
            if (!Entries.TryGetValue(name, out var e) || !e.Loaded)
                ProfileSettings.Stopped(name);
            else if (e.Installed != null && !Preparing.Exists(p => p.Entry == e))
                StartPrepare(e, Hash(e.Installed), hotReload: false);
        }
    }
}
