using System.Text.Json;
using System.Text.Json.Serialization;

namespace ChaosGate;

/// <summary>A ChaosGate plugin. One public, parameterless type per plugin assembly implements this.</summary>
public interface IChaosPlugin : IDisposable
{
    /// <summary>Called once after loading, before the first Draw.</summary>
    void Initialize(PluginContext context);

    /// <summary>Called every frame on the render thread, inside the ImGui frame.</summary>
    void Draw() { }

    bool HasSettings => false;

    /// <summary>Body of the plugin's settings window, opened from the installer.</summary>
    void DrawSettings() { }
}

/// <summary>plugin.json next to the plugin assembly.</summary>
public sealed class PluginManifest
{
    public string InternalName { get; set; } = "";
    public string Name { get; set; } = "";
    public string Author { get; set; } = "";
    public string Version { get; set; } = "0.0.0";
    public string Description { get; set; } = "";
    public string Assembly { get; set; } = "";
    public string[] Tags { get; set; } = Array.Empty<string>();
    public int ApiLevel { get; set; } = 1;
    public string Changelog { get; set; } = "";
    /// <summary>Game client versions (as the exe reports them, for example "v0.1.720a") or client exe SHA-256 values this
    /// plugin was made for. Empty: any client.</summary>
    public string[] Clients { get; set; } = Array.Empty<string>();

    [JsonIgnore] public string Directory { get; internal set; } = "";

    internal Version ParsedVersion => System.Version.TryParse(Version, out var v) ? v : new Version(0, 0);

    internal static PluginManifest? Read(string dir)
    {
        try
        {
            var path = Path.Combine(dir, "plugin.json");
            if (!File.Exists(path))
                return null;
            var m = JsonSerializer.Deserialize<PluginManifest>(File.ReadAllText(path), Json.Options);
            if (m == null || m.InternalName.Length == 0 || m.Assembly.Length == 0)
                return null;
            m.Name = ThirdParty.Clip(m.Name ?? "", 64, lines: false);
            if (m.Name.Length == 0)
                m.Name = m.InternalName;
            m.Clients = (m.Clients ?? Array.Empty<string>()).Where(c => c != null).ToArray();
            m.Directory = dir;
            return m;
        }
        catch (Exception)
        {
            return null;
        }
    }
}

public sealed class PluginLog
{
    private readonly string _prefix;
    internal PluginLog(string name) => _prefix = name;
    public void Info(string message) => Host.Log($"{_prefix}: {message}");
    public void Error(string message) => Host.Log($"{_prefix}: ERROR {message}");
    public void Error(Exception ex, string message) => Host.Log($"{_prefix}: ERROR {message}: {ex}");
}

/// <summary>A window message as the game is about to receive it. Set Handled to keep it from the game.</summary>
public sealed class WindowMessage
{
    public nint Hwnd { get; internal set; }
    public uint Msg { get; internal set; }
    public ulong WParam { get; internal set; }
    public long LParam { get; internal set; }
    public bool Handled { get; set; }
    public long Result { get; set; }
}

public sealed unsafe partial class GameInfo
{
    internal GameInfo() { }
    public nint WindowHandle => Native.Api->WindowHandle();
    public string ClientVersion => Native.ClientVersion();
    public bool IsFocused => Native.Api->GameFocused() != 0;
    public double Time => Native.Api->Time();

    /// <summary>Posts a key press or release to the game window; works without focus.</summary>
    public void PostKey(int virtualKey, bool down) => Native.Api->PostKey((uint)virtualKey, down ? (byte)1 : (byte)0);

    /// <summary>A text field of the game has focus (login, chat, forms, Options; not the developer console).
    /// Plugins that synthesize input must hold off while this is true.</summary>
    public bool TextInputOpen => Native.Api->TextInputActive() != 0;

    /// <summary>The ChaosGate plugin manager is open. Keys typed into it still reach the game
    /// window as messages, so input trackers should ignore them.</summary>
    public bool OverlayMenuOpen => Native.Api->MenuOpen() != 0;

    /// <summary>Changes a display setting live (API level 5); false when refused. "hdr on|off", "exposure 0.5-2", "ssao 0-1",
    /// "shadow_distance 0-24000", "distant_lod on|off", "presentation_filter linear|nearest", "deflicker on|off".</summary>
    public bool SetDisplay(string command)
    {
        if (Native.Api == null || string.IsNullOrWhiteSpace(command))
            return false;
        var bytes = System.Text.Encoding.UTF8.GetBytes(command + "\0");
        fixed (byte* p = bytes) return Native.Api->GraphicsCommand(p) != 0;
    }

    /// <summary>Progress of <see cref="SetDisplay"/>: the first command finds the client's settings, which takes a moment.</summary>
    public DisplayState DisplayState =>
        Native.Api == null ? DisplayState.Unavailable : (DisplayState)Native.Api->GraphicsState();
}

public enum DisplayState { Idle = 0, Locating = 1, Ready = 2, Unavailable = 3 }

/// <summary>Everything a plugin gets from ChaosGate.</summary>
public sealed partial class PluginContext
{
    internal PluginContext(PluginManifest manifest)
    {
        Manifest = manifest;
        Log = new PluginLog(manifest.InternalName);
        ConfigDirectory = Path.Combine(Host.HomeDir, "pluginConfigs", manifest.InternalName);
        Memory = new GameMemory(manifest.InternalName);
    }

    public PluginManifest Manifest { get; }
    public PluginLog Log { get; }
    public GameInfo Game { get; } = new();
    public GameMemory Memory { get; }
    public string ConfigDirectory { get; }

    /// <summary>Raised on the window thread for every message before the game sees it.</summary>
    public event Action<WindowMessage>? WindowMessage;

    /// <summary>Raised every frame on the render thread, before Draw.</summary>
    public event Action? Update;

    /// <summary>Shows a toast in the corner (any thread). Respects the user's notification setting.</summary>
    public void Notify(string title, string text = "", NotifyKind kind = NotifyKind.Info) =>
        Notifications.Add(title, text, kind);

    private string? _restartReason;

    /// <summary>Tells the player that a change shows only after restarting the game (API level 21, any thread); null clears it.
    /// ChaosGate marks the plugin's card and settings window and shows a toast once per session.</summary>
    public void RestartNeeded(string? reason) =>
        Volatile.Write(ref _restartReason, string.IsNullOrWhiteSpace(reason) ? null : reason.Trim());

    internal string? RestartReason => Volatile.Read(ref _restartReason);

    private string? _updateReason;

    /// <summary>Tells the player that the plugin, or a part of it, is off because it does not fit this version of the game
    /// (API level 28, any thread); null clears it. ChaosGate marks the plugin's card and names the plugin in one notice at game start.</summary>
    public void NeedsUpdate(string? reason) =>
        Volatile.Write(ref _updateReason, string.IsNullOrWhiteSpace(reason) ? null : reason.Trim());

    internal string? UpdateReason => Volatile.Read(ref _updateReason);

    private ContentUpdate? _contentUpdate;

    /// <summary>Lists an update of something the plugin installs itself, such as a texture pack, on its card and on the Updates page
    /// (API level 27, any thread); null clears it. start runs on the render thread; without it the Update button is greyed out.</summary>
    public void OfferUpdate(string? text, Action? start = null) =>
        Volatile.Write(ref _contentUpdate, string.IsNullOrWhiteSpace(text) ? null : new ContentUpdate(text.Trim(), start));

    internal ContentUpdate? ContentUpdate => Volatile.Read(ref _contentUpdate);

    internal void RaiseWindowMessage(WindowMessage m) => WindowMessage?.Invoke(m);
    internal void RaiseUpdate() => Update?.Invoke();

    public T LoadConfig<T>() where T : new()
    {
        try
        {
            var path = Path.Combine(ConfigDirectory, "config.json");
            if (File.Exists(path))
                return SafeFile.Read<T>(path);
        }
        catch (Exception ex)
        {
            Log.Error(ex, "config could not be read, using defaults");
        }
        return new T();
    }

    public void SaveConfig<T>(T config)
    {
        Directory.CreateDirectory(ConfigDirectory);
        var path = Path.Combine(ConfigDirectory, "config.json");
        SafeFile.Write(path, JsonSerializer.Serialize(config, Json.Options));
    }
}

internal static class Json
{
    public static readonly JsonSerializerOptions Options = new()
    {
        WriteIndented = true,
        PropertyNameCaseInsensitive = true,
        ReadCommentHandling = JsonCommentHandling.Skip,
        AllowTrailingCommas = true,
    };
}

internal sealed record ContentUpdate(string Text, Action? Start);
