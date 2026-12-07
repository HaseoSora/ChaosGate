using System.Reflection;
using System.Runtime.Loader;
using System.Security.Cryptography;
using System.Text.Json;

namespace ChaosGate;

internal sealed class PluginState
{
    public List<string> Enabled { get; set; } = new();
    public bool AutoUpdate { get; set; } = true;
    public bool HotReload { get; set; } = true;
    public Dictionary<string, List<string>> Profiles { get; set; } = new(StringComparer.OrdinalIgnoreCase);
}

// Plugin assemblies load from memory into a collectible context, so their files stay unlocked and can be replaced
// while the game runs.
internal sealed class PluginLoadContext : AssemblyLoadContext
{
    private readonly string _dir;

    public PluginLoadContext(string name, string dir) : base(name, isCollectible: true) => _dir = dir;

    private readonly List<GameTexture> _textures = new();
    internal void Track(GameTexture t) { lock (_textures) _textures.Add(t); }
    internal void Forget(GameTexture t) { lock (_textures) _textures.Remove(t); }

    // Frees what the plugin did not dispose; returns how many were left.
    internal int ReleaseTextures()
    {
        GameTexture[] left;
        lock (_textures)
        {
            left = _textures.ToArray();
            _textures.Clear();
        }
        foreach (var t in left)
            t.Dispose();
        return left.Length;
    }

    protected override Assembly? Load(AssemblyName name)
    {
        if (name.Name == typeof(Host).Assembly.GetName().Name)
            return typeof(Host).Assembly;
        var path = Path.Combine(_dir, name.Name + ".dll");
        return File.Exists(path) ? LoadBytes(path) : null;
    }

    public Assembly LoadBytes(string path)
    {
        using var dll = new MemoryStream(File.ReadAllBytes(path));
        var pdbPath = Path.ChangeExtension(path, ".pdb");
        if (!File.Exists(pdbPath))
            return LoadFromStream(dll);
        using var pdb = new MemoryStream(File.ReadAllBytes(pdbPath));
        return LoadFromStream(dll, pdb);
    }
}

internal sealed class PluginEntry
{
    private PluginManifest? _installed, _available, _last;

    public PluginManifest? Installed { get => _installed; set { _installed = value; _last = value ?? _last; } }
    public PluginManifest? Available { get => _available; set { _available = value; _last = value ?? _last; } }

    // Falls back to the last manifest seen, so a plugin whose folder vanished can still be named and unloaded.
    public PluginManifest Display => _installed ?? _available ?? _last!;
    public string InternalName => Display.InternalName;

    public PluginLoadContext? Context;
    public IChaosPlugin? Instance;
    public PluginContext? PluginContext;
    public string LoadedHash = "";
    public string? Error;
    public bool SettingsOpen;
    public double DrawMs;

    public bool Loaded => Instance != null;
    public bool UpdateAvailable => Installed != null && Available != null && Available.ParsedVersion > Installed.ParsedVersion;
}

internal static class PluginManager
{
    private static readonly object Gate = new();
    private static readonly List<FileSystemWatcher> Watchers = new();
    private static long _dirtySince;

    public static readonly Dictionary<string, PluginEntry> Entries = new(StringComparer.OrdinalIgnoreCase);
    public static volatile PluginEntry[] Active = Array.Empty<PluginEntry>();
    public static PluginState State = new();

// Never reuse a level number: an older ChaosGate that accepted it would load a plugin it cannot run.
#if CHAOSGATE_EXT
    private static readonly int[] ApiLevels = { 1, 3, 5, 6, 7, 8 };
#else
    private static readonly int[] ApiLevels = { 1, 3, 5, 7 };
#endif

    public static string InstalledRoot => Path.Combine(Host.HomeDir, "plugins");
    public static string AvailableRoot => Path.Combine(Host.AppDir, "plugins-available");
    private static string StatePath => Path.Combine(Host.HomeDir, "plugins.json");

    public static void Start()
    {
        LoadState();
        Directory.CreateDirectory(InstalledRoot);
        Rescan();
        // Versions published while the game was closed never raise a watcher event.
        if (State.AutoUpdate)
            foreach (var e in Entries.Values.Where(e => e.UpdateAvailable).ToList())
            {
                Host.Log($"auto-updating {e.InternalName} {e.Installed!.Version} -> {e.Available!.Version}");
                Install(e);
            }
        foreach (var e in Entries.Values.Where(e => !e.Loaded && e.Installed != null && State.Enabled.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase)).ToList())
            Load(e);
        Watch(InstalledRoot);
        Watch(AvailableRoot);
    }

    private static void Watch(string root)
    {
        if (!Directory.Exists(root))
            return;
        var w = new FileSystemWatcher(root) { IncludeSubdirectories = true, NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite | NotifyFilters.Size | NotifyFilters.DirectoryName };
        FileSystemEventHandler mark = (_, _) => Interlocked.Exchange(ref _dirtySince, Environment.TickCount64);
        w.Changed += mark;
        w.Created += mark;
        w.Deleted += mark;
        w.Renamed += (_, _) => Interlocked.Exchange(ref _dirtySince, Environment.TickCount64);
        w.EnableRaisingEvents = true;
        Watchers.Add(w);
    }

    // Render thread, once per frame. Waits for writes to settle before acting.
    public static void Tick()
    {
        var since = Interlocked.Read(ref _dirtySince);
        if (since == 0 || Environment.TickCount64 - since < 1000)
            return;
        Interlocked.CompareExchange(ref _dirtySince, 0, since);
        Rescan();
        foreach (var e in Entries.Values.ToList())
        {
            if (e.UpdateAvailable && State.AutoUpdate)
            {
                var from = e.Installed!.Version;
                Host.Log($"auto-updating {e.InternalName} {from} -> {e.Available!.Version}");
                Install(e);
                if (e.Error == null)
                    Notifications.Add("Plugin updated", $"{e.Display.Name} {from} -> {e.Display.Version}", NotifyKind.Success);
            }
            else if (e.Loaded && State.HotReload && e.Installed != null && Hash(e.Installed) != e.LoadedHash)
            {
                Host.Log($"reloading {e.InternalName}: files changed");
                Unload(e);
                Load(e);
            }
        }
    }

    public static void Rescan()
    {
        var installed = Scan(InstalledRoot);
        var available = Scan(AvailableRoot);
        foreach (var e in Entries.Values)
        {
            e.Installed = null;
            e.Available = null;
        }
        foreach (var m in installed)
            Get(m.InternalName).Installed = m;
        foreach (var m in available)
            Get(m.InternalName).Available = m;
        foreach (var (key, e) in Entries.Where(kv => kv.Value.Installed == null && kv.Value.Available == null).ToList())
        {
            if (e.Loaded)
            {
                Host.Log($"{key}: files removed while loaded, unloading");
                Unload(e);
            }
            Entries.Remove(key);
        }
    }

    private static PluginEntry Get(string name)
    {
        if (!Entries.TryGetValue(name, out var e))
            Entries[name] = e = new PluginEntry();
        return e;
    }

    private static List<PluginManifest> Scan(string root)
    {
        var list = new List<PluginManifest>();
        if (!Directory.Exists(root))
            return list;
        foreach (var dir in Directory.GetDirectories(root))
            if (!dir.EndsWith(".new", StringComparison.OrdinalIgnoreCase) && !dir.EndsWith(".old", StringComparison.OrdinalIgnoreCase)
                && PluginManifest.Read(dir) is { } m)
                list.Add(m);
        return list;
    }

    public static bool IsEnabled(PluginEntry e) => State.Enabled.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase);

    public static void SetEnabled(PluginEntry e, bool enabled)
    {
        State.Enabled.RemoveAll(n => n.Equals(e.InternalName, StringComparison.OrdinalIgnoreCase));
        if (enabled)
            State.Enabled.Add(e.InternalName);
        SaveState();
        if (enabled && !e.Loaded)
            Load(e);
        else if (!enabled && e.Loaded)
            Unload(e);
    }

    public static void Install(PluginEntry e)
    {
        if (e.Available == null)
            return;
        var wasLoaded = e.Loaded;
        Unload(e);
        var target = Path.Combine(InstalledRoot, e.Available.InternalName);
        try
        {
            var staging = target + ".new";
            var old = target + ".old";
            if (Directory.Exists(staging))
                Directory.Delete(staging, true);
            if (Directory.Exists(old))
                Directory.Delete(old, true);
            CopyDirectory(e.Available.Directory, staging);
            var hadTarget = Directory.Exists(target);
            if (hadTarget)
                Directory.Move(target, old);
            try
            {
                Directory.Move(staging, target);
            }
            catch
            {
                if (hadTarget && !Directory.Exists(target))
                    Directory.Move(old, target);
                throw;
            }
            try
            {
                if (hadTarget)
                    Directory.Delete(old, true);
            }
            catch (Exception ex)
            {
                Host.Log($"{e.InternalName}: old copy left in {old}: {ex.Message}");
            }
            e.Error = null;
        }
        catch (Exception ex)
        {
            e.Error = "install failed: " + ex.Message;
            Host.Log($"{e.InternalName}: {e.Error}");
        }
        Rescan();
        if (e.Installed != null && (wasLoaded || IsEnabled(e)))
            Load(e);
    }

    public static void Uninstall(PluginEntry e)
    {
        Unload(e);
        State.Enabled.RemoveAll(n => n.Equals(e.InternalName, StringComparison.OrdinalIgnoreCase));
        SaveState();
        try
        {
            if (e.Installed != null)
                Directory.Delete(e.Installed.Directory, true);
            e.Error = null;
        }
        catch (Exception ex)
        {
            e.Error = "uninstall failed: " + ex.Message;
        }
        Rescan();
    }

    public static void Load(PluginEntry e)
    {
        var m = e.Installed;
        if (m == null || e.Loaded)
            return;
        if (!ApiLevels.Contains(m.ApiLevel))
        {
            e.Error = $"needs API level {m.ApiLevel}; this ChaosGate provides {string.Join(", ", ApiLevels)}";
            return;
        }
        PluginLoadContext? alc = null;
        PluginContext? ctx = null;
        try
        {
            alc = new PluginLoadContext("plugin:" + m.InternalName, m.Directory);
            var asm = alc.LoadBytes(Path.Combine(m.Directory, m.Assembly));
            var type = asm.GetExportedTypes().FirstOrDefault(t => typeof(IChaosPlugin).IsAssignableFrom(t) && !t.IsAbstract)
                       ?? throw new InvalidOperationException("no public IChaosPlugin type");
            var instance = (IChaosPlugin)Activator.CreateInstance(type)!;
            ctx = new PluginContext(m);
            instance.Initialize(ctx);
            e.Context = alc;
            e.Instance = instance;
            e.PluginContext = ctx;
            e.LoadedHash = Hash(m);
            e.Error = null;
            Host.Log($"loaded {m.InternalName} {m.Version}");
        }
        catch (Exception ex)
        {
            ctx?.Memory.Release();
            alc?.ReleaseTextures();
            e.Error = (ex is TargetInvocationException { InnerException: { } inner } ? inner : ex).Message;
            Host.Log($"{m.InternalName}: load failed: {ex}");
            alc?.Unload();
        }
        Publish();
    }

    public static void Unload(PluginEntry e)
    {
        if (e.Instance == null)
            return;
        try { e.PluginContext?.Memory.Release(); }
        catch (Exception ex) { Host.Log($"{e.InternalName}: memory release threw: {ex.Message}"); }
        try { e.Instance.Dispose(); }
        catch (Exception ex) { Host.Log($"{e.InternalName}: Dispose threw: {ex.Message}"); }
        try
        {
            var left = e.Context?.ReleaseTextures() ?? 0;
            if (left > 0)
                Host.Log($"{e.InternalName}: freed {left} texture(s) it did not dispose");
        }
        catch (Exception ex) { Host.Log($"{e.InternalName}: texture release threw: {ex.Message}"); }
        e.Instance = null;
        e.PluginContext = null;
        e.SettingsOpen = false;
        e.Context?.Unload();
        e.Context = null;
        Publish();
        Host.Log($"unloaded {e.InternalName}");
    }

    public static void Fault(PluginEntry e, Exception ex)
    {
        Host.Log($"{e.InternalName}: disabled after an error: {ex}");
        Unload(e);
        e.Error = "stopped after an error: " + ex.Message;
        Notifications.Add("Plugin stopped", $"{e.Display.Name}: {ex.Message}", NotifyKind.Error);
    }

    public static void ApplyProfile(List<string> plugins)
    {
        foreach (var e in Entries.Values.Where(x => x.Installed != null).ToList())
            SetEnabled(e, plugins.Contains(e.InternalName, StringComparer.OrdinalIgnoreCase));
    }

    private static void Publish() => Active = Entries.Values.Where(x => x.Loaded).ToArray();

    private static string Hash(PluginManifest m)
    {
        try
        {
            using var sha = SHA256.Create();
            foreach (var f in Directory.GetFiles(m.Directory).OrderBy(f => f, StringComparer.OrdinalIgnoreCase))
            {
                var bytes = File.ReadAllBytes(f);
                sha.TransformBlock(bytes, 0, bytes.Length, null, 0);
            }
            sha.TransformFinalBlock(Array.Empty<byte>(), 0, 0);
            return Convert.ToHexString(sha.Hash!);
        }
        catch (IOException)
        {
            return "";
        }
    }

    private static void CopyDirectory(string from, string to)
    {
        Directory.CreateDirectory(to);
        foreach (var f in Directory.GetFiles(from))
            File.Copy(f, Path.Combine(to, Path.GetFileName(f)), overwrite: true);
        foreach (var d in Directory.GetDirectories(from))
            CopyDirectory(d, Path.Combine(to, Path.GetFileName(d)));
    }

    private static void LoadState()
    {
        try
        {
            if (File.Exists(StatePath))
                State = JsonSerializer.Deserialize<PluginState>(File.ReadAllText(StatePath), Json.Options) ?? new PluginState();
                State.Profiles = new Dictionary<string, List<string>>(State.Profiles, StringComparer.OrdinalIgnoreCase);
        }
        catch (Exception ex)
        {
            Host.Log("plugins.json unreadable, starting fresh: " + ex.Message);
        }
    }

    public static void SaveState()
    {
        try
        {
            Directory.CreateDirectory(Host.HomeDir);
            File.WriteAllText(StatePath + ".tmp", JsonSerializer.Serialize(State, Json.Options));
            File.Move(StatePath + ".tmp", StatePath, overwrite: true);
        }
        catch (Exception ex)
        {
            Host.Log("plugins.json could not be saved: " + ex.Message);
        }
    }
}
