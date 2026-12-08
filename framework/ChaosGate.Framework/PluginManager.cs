using System.Diagnostics;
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
    public bool LocalSource { get; set; } = true;
    public bool RemoteSource { get; set; } = true;
    public string RemoteUrl { get; set; } = PluginManager.DefaultRemoteUrl;
    public bool AutoUpdateRemote { get; set; }
    // "Receive testing versions", and the plugins opted in to them in their details.
    public bool Testing { get; set; }
    public List<string> TestingPlugins { get; set; } = new();
    public Dictionary<string, List<string>> Profiles { get; set; } = new(StringComparer.OrdinalIgnoreCase);
    // Plugins that asked for texture swaps at the next start.
    public List<string> TextureSwap { get; set; } = new();
    // Per plugin, textures it asked the overlay to prepare for live changes ("WxH exact|mask hash xK").
    public Dictionary<string, List<string>> TextureKeys { get; set; } = new(StringComparer.OrdinalIgnoreCase);
}

// Plugin assemblies load from memory into a collectible context, so their files stay unlocked and can be replaced
// while the game runs.
internal sealed class PluginLoadContext : AssemblyLoadContext
{
    private readonly string _dir;

    public PluginLoadContext(string name, string dir) : base(name, isCollectible: true) => _dir = dir;

    private readonly List<GameTexture> _textures = new();
    private bool _released;

    internal bool Released { get { lock (_textures) return _released; } }

    // False once the plugin's textures were released: a worker that creates one after unload must dispose it.
    internal bool Track(GameTexture t)
    {
        lock (_textures)
        {
            if (_released)
                return false;
            _textures.Add(t);
            return true;
        }
    }

    internal void Forget(GameTexture t) { lock (_textures) _textures.Remove(t); }

    private readonly List<TextureSwap> _swaps = new();

    internal bool Track(TextureSwap s)
    {
        lock (_textures)
        {
            if (_released)
                return false;
            _swaps.Add(s);
            return true;
        }
    }

    internal void Forget(TextureSwap s) { lock (_textures) _swaps.Remove(s); }

    // Frees what the plugin did not dispose; returns how many were left.
    internal int ReleaseTextures()
    {
        GameTexture[] left;
        TextureSwap[] swaps;
        lock (_textures)
        {
            _released = true;
            left = _textures.ToArray();
            _textures.Clear();
            swaps = _swaps.ToArray();
            _swaps.Clear();
        }
        foreach (var t in left)
            t.Dispose();
        foreach (var s in swaps)
            s.Dispose();
        TextPages.Release(this);
        return left.Length + swaps.Length;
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

// One load of a plugin as the window thread sees it. Counted, not locked: the render thread holds the ImGui lock a handler may need.
internal sealed class PluginSession
{
    public readonly PluginContext Context;
    private int _inFlight, _stopping;
    public int Faults;
    public volatile Exception? Fault;

    public PluginSession(PluginContext context) => Context = context;

    public bool TryEnter()
    {
        Interlocked.Increment(ref _inFlight);
        if (Volatile.Read(ref _stopping) == 0)
            return true;
        Interlocked.Decrement(ref _inFlight);
        return false;
    }

    public void Exit() => Interlocked.Decrement(ref _inFlight);

    // Interlocked on both sides: a handler either sees the flag or is counted. True when none is running.
    public bool Stop()
    {
        Interlocked.Exchange(ref _stopping, 1);
        return Idle;
    }

    public bool Idle => Interlocked.CompareExchange(ref _inFlight, 0, 0) == 0;
}

// A plugin removed from its entry whose Dispose waits until no window message handler is running.
internal sealed record RetiredPlugin(string Name, IChaosPlugin Instance, PluginContext? Context, PluginLoadContext? Alc, PluginSession? Session);

internal sealed class PluginEntry
{
    private PluginManifest? _installed, _available, _last;
    private RemotePlugin? _remote;

    public PluginManifest? Installed { get => _installed; set { _installed = value; _last = value ?? _last; } }
    public PluginManifest? Available { get => _available; set { _available = value; _last = value ?? _last; } }
    public RemotePlugin? Remote { get => _remote; set { _remote = value; _last = value?.Manifest ?? _last; } }

    // Falls back to the last manifest seen, so a plugin whose folder vanished can still be named and unloaded.
    public PluginManifest Display => _installed ?? Offer ?? _available ?? _remote?.Manifest ?? _last!;
    public string InternalName => Display.InternalName;

    public PluginLoadContext? Context;
    public IChaosPlugin? Instance;
    public PluginContext? PluginContext;
    public volatile PluginSession? Session;
    // Hash of the installed files at the last load attempt, successful or not.
    public string LoadedHash = "";
    // Hash of the plugins-available folder at the last auto-update attempt; a failed update is retried only after it changes.
    public string TriedAvailableHash = "";
    public bool RetryUpdate;
    public string? Error;
    public string? InstallError;
    public bool SettingsOpen;
    public double DrawMs;
    public bool StackWarned;

    public bool Loaded => Instance != null;

    // Remote source state. Official means the files match a signed release.
    public bool Downloading => PluginManager.IsDownloading(InternalName);
    public bool InstalledOfficial, AvailableOfficial, InstalledTesting;
    // Both list entries for this plugin while the GitHub source is on; Remote is the one offered.
    public RemotePlugin? StableRemote, TestingRemote;
    public string NotifiedRemote = "", TriedRemote = "";

    private PluginManifest? Signed => _remote is { Verified: true } r ? r.Manifest : null;

    // Newest version the sources offer, accepted or not. A tie goes to the remote copy unless the local one matches it.
    public PluginManifest? Newest => Pick(_available, Signed, _ => true);

    // Newest version this ChaosGate can load that is not revoked or held for this game version.
    public PluginManifest? Offer => Pick(_available, Signed, m => PluginManager.Offerable(this, m));

    public bool OfferIsRemote => Offer is { } o && ReferenceEquals(o, Signed);
    public bool OfferOfficial => OfferIsRemote || (Offer != null && ReferenceEquals(Offer, _available) && AvailableOfficial);

    private PluginManifest? Pick(PluginManifest? local, PluginManifest? remote, Func<PluginManifest, bool> ok)
    {
        if (local != null && !ok(local))
            local = null;
        if (remote != null && !ok(remote))
            remote = null;
        if (local == null || remote == null)
            return local ?? remote;
        if (local.ParsedVersion == remote.ParsedVersion)
            return AvailableOfficial ? local : remote;
        return local.ParsedVersion > remote.ParsedVersion ? local : remote;
    }

    public bool UpdateAvailable => Installed != null && Offer != null && Offer.ParsedVersion > Installed.ParsedVersion;
    public bool UpdateBlocked => Installed != null && !UpdateAvailable && Newest is { } n && n.ParsedVersion > Installed.ParsedVersion;
}

internal static partial class PluginManager
{
    private static readonly object Gate = new();
    private static readonly List<FileSystemWatcher> Watchers = new();
    private static long _dirtySince;

    public static readonly Dictionary<string, PluginEntry> Entries = new(StringComparer.OrdinalIgnoreCase);
    public static volatile PluginEntry[] Active = Array.Empty<PluginEntry>();
    public static PluginState State = new();

// Never reuse a level number: an older ChaosGate that accepted it would load a plugin it cannot run.
#if CHAOSGATE_EXT
    private static readonly int[] ApiLevels = { 1, 3, 5, 6, 7, 8, 9, 10, 11, 12 };
#else
    private static readonly int[] ApiLevels = { 1, 3, 5, 7, 8, 9, 10, 11, 12 };
#endif

    // First ChaosGate version that accepted each level. 2 and 4 are retired.
    private static readonly Dictionary<int, string> LevelSince = new() { [1] = "0.4.0", [3] = "0.6.0", [5] = "0.8.0", [6] = "0.8.0", [7] = "0.8.0", [8] = "0.8.2", [9] = "0.8.4", [10] = "0.8.5", [11] = "0.8.6", [12] = "0.8.7" };

    public static bool Accepts(int level) => ApiLevels.Contains(level);

    public static string? Since(int level) => LevelSince.GetValueOrDefault(level);

    // Completes a sentence that starts with "This plugin" or "Version X".
    public static string Refusal(int level) =>
        level > LevelSince.Keys.Max() ? $"needs a newer ChaosGate (this one is {Host.Version})"
        : LevelSince.ContainsKey(level) ? "is not supported by this ChaosGate build"
        : "was made for an older ChaosGate";

    public static string InstalledRoot => Path.Combine(Host.HomeDir, "plugins");
    public static string AvailableRoot => Path.Combine(Host.AppDir, "plugins-available");
    private static string StatePath => Path.Combine(Host.HomeDir, "plugins.json");

    public static void Start()
    {
        _renderThread = Environment.CurrentManagedThreadId;
        LoadState();
        Directory.CreateDirectory(InstalledRoot);
        LoadOrigins();
        LoadListCache();
        CleanDownloads();
        Rescan();
        // Versions published while the game was closed never raise a watcher event.
        var attempted = new HashSet<PluginEntry>();
        if (State.AutoUpdate)
            foreach (var e in Entries.Values.Where(e => e.UpdateAvailable && !e.OfferIsRemote).ToList())
            {
                attempted.Add(e);
                AutoUpdate(e);
            }
        foreach (var e in Entries.Values.Where(e => !e.Loaded && !attempted.Contains(e) && e.Installed != null && IsEnabled(e)).ToList())
            Load(e);
        Watch(InstalledRoot);
        Watch(AvailableRoot);
        if (RemoteActive)
            CheckForUpdates();
    }

    private static void Watch(string root)
    {
        if (!Directory.Exists(root))
            return;
        var w = new FileSystemWatcher(root) { IncludeSubdirectories = true, NotifyFilter = NotifyFilters.FileName | NotifyFilters.LastWrite | NotifyFilters.Size | NotifyFilters.DirectoryName };
        // Install's own .new/.old staging folders must not trigger another round.
        FileSystemEventHandler mark = (_, a) =>
        {
            if (!IsStaging(root, a.FullPath))
                Interlocked.Exchange(ref _dirtySince, Environment.TickCount64);
        };
        w.Changed += mark;
        w.Created += mark;
        w.Deleted += mark;
        w.Renamed += (_, a) =>
        {
            if (!IsStaging(root, a.FullPath) && !IsStaging(root, a.OldFullPath))
                Interlocked.Exchange(ref _dirtySince, Environment.TickCount64);
        };
        w.EnableRaisingEvents = true;
        Watchers.Add(w);
    }

    private static bool IsStaging(string root, string path)
    {
        var top = Path.GetRelativePath(root, path).Split(Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar)[0];
        return top.EndsWith(".new", StringComparison.OrdinalIgnoreCase) || top.EndsWith(".old", StringComparison.OrdinalIgnoreCase);
    }

    // Render thread, once per frame. Waits for writes to settle before acting.
    public static void Tick()
    {
        TickRemote();
        var since = Interlocked.Read(ref _dirtySince);
        if (since == 0 || Environment.TickCount64 - since < 1000)
            return;
        Interlocked.CompareExchange(ref _dirtySince, 0, since);
        TreeCache.Clear();
        Rescan();
        foreach (var e in Entries.Values.ToList())
        {
            // A failed update (for example one copied while its files were still being written) is retried
            // only once the plugin source changes again.
            if (State.AutoUpdate && e.Available != null && !e.OfferIsRemote && (e.UpdateAvailable || (e.RetryUpdate && Accepts(e.Available.ApiLevel)))
                && Hash(e.Available) != e.TriedAvailableHash)
            {
                AutoUpdate(e);
            }
            else if (e.Loaded && State.HotReload && e.Installed != null && Hash(e.Installed) != e.LoadedHash)
            {
                Host.Log($"reloading {e.InternalName}: files changed");
                Unload(e);
                Load(e);
            }
            else if (!e.Loaded && e.Error != null && e.Installed != null && State.HotReload && IsEnabled(e) && Hash(e.Installed) != e.LoadedHash)
            {
                Host.Log($"retrying {e.InternalName}: its files changed");
                Load(e);
            }
        }
    }

    private static void AutoUpdate(PluginEntry e)
    {
        var from = e.Installed?.Version ?? "none";
        var to = e.Available!.Version;
        Host.Log($"auto-updating {e.InternalName} {from} -> {to}");
        e.TriedAvailableHash = Hash(e.Available);
        var installed = Install(e);
        e.RetryUpdate = !installed || e.Error != null;
        if (!e.RetryUpdate)
            Notifications.Add("Plugin updated", $"{e.Display.Name} {from} -> {to}", NotifyKind.Success);
        else
            Notifications.Add("Plugin update failed", $"{e.Display.Name} {to}: {e.InstallError ?? e.Error}", NotifyKind.Error);
    }

    /// <summary>Grows with every rescan, so views can drop what they cached for folders that went away.</summary>
    public static int ScanCount { get; private set; }

    public static void Rescan()
    {
        ScanCount++;
        var installed = Scan(InstalledRoot);
        var available = State.LocalSource ? Scan(AvailableRoot) : new List<PluginManifest>();
        foreach (var e in Entries.Values)
        {
            e.Installed = null;
            e.Available = null;
            e.Remote = null;
            e.StableRemote = null;
            e.TestingRemote = null;
        }
        foreach (var m in installed)
            Get(m.InternalName).Installed = m;
        foreach (var m in available)
            Get(m.InternalName).Available = m;
        if (RemoteActive)
            AssignRemote();
        foreach (var (key, e) in Entries.Where(kv => kv.Value.Installed == null && kv.Value.Available == null && kv.Value.Remote == null).ToList())
        {
            if (e.Loaded)
            {
                Host.Log($"{key}: files removed while loaded, unloading");
                Unload(e);
            }
            Entries.Remove(key);
        }
        UpdateOfficial();
        SyncTextureSwap();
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
        SyncTextureSwap();
        if (enabled)
        {
            if (!e.Loaded)
                Load(e);
            return;
        }
        e.SettingsOpen = false;
        if (e.Loaded)
            Unload(e);
        e.Error = null;
    }

    // True when the plugin source was copied in. Copy errors go to InstallError, load errors to Error.
    public static bool Install(PluginEntry e, PluginManifest? source = null)
    {
        source ??= e.Available;
        if (source == null)
            return false;
        if (RevokedBy(source) is { } revoked)
        {
            e.InstallError = $"Not installed: version {source.Version} was revoked.";
            Host.Log($"{source.InternalName} {source.Version}: not installed, revoked: {revoked.Reason}");
            return false;
        }
        var wasLoaded = e.Loaded;
        var ok = false;
        Unload(e);
        // The new version asks again in Initialize if it still swaps textures. Key requests stay, so the overlay
        // keeps preparing the texture across the update's restart.
        if (State.TextureSwap.RemoveAll(n => n.Equals(source.InternalName, StringComparison.OrdinalIgnoreCase)) > 0)
            SaveState();
        var target = Path.Combine(InstalledRoot, source.InternalName);
        try
        {
            var staging = target + ".new";
            var old = target + ".old";
            if (Directory.Exists(staging))
                Directory.Delete(staging, true);
            if (Directory.Exists(old))
                Directory.Delete(old, true);
            CopyDirectory(source.Directory, staging);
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
            e.InstallError = null;
            ok = true;
        }
        catch (Exception ex)
        {
            e.InstallError = "Install failed: " + ex.Message;
            Host.Log($"{e.InternalName}: {e.InstallError}");
        }
        TreeCache.Clear();
        Rescan();
        if (e.Installed != null && (wasLoaded || IsEnabled(e)))
            Load(e);
        return ok;
    }

    public static void Uninstall(PluginEntry e)
    {
        e.SettingsOpen = false;
        Unload(e);
        State.Enabled.RemoveAll(n => n.Equals(e.InternalName, StringComparison.OrdinalIgnoreCase));
        State.TextureSwap.RemoveAll(n => n.Equals(e.InternalName, StringComparison.OrdinalIgnoreCase));
        State.TextureKeys.Remove(e.InternalName);
        SaveState();
        ForgetOrigin(e.InternalName);
        try
        {
            if (e.Installed != null)
                Directory.Delete(e.Installed.Directory, true);
            e.Error = null;
            e.InstallError = null;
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
        e.LoadedHash = Hash(m);
        if (!Accepts(m.ApiLevel))
        {
            e.Error = $"This plugin {Refusal(m.ApiLevel)}.";
            Host.Log($"{m.InternalName}: not loaded, API level {m.ApiLevel} is not accepted");
            return;
        }
        if (Held(e))
            return;
        PluginLoadContext? alc = null;
        PluginContext? ctx = null;
        try
        {
            alc = new PluginLoadContext(ContextPrefix + m.InternalName, m.Directory);
            var asm = alc.LoadBytes(Path.Combine(m.Directory, m.Assembly));
            var type = asm.GetExportedTypes().FirstOrDefault(t => typeof(IChaosPlugin).IsAssignableFrom(t) && !t.IsAbstract)
                       ?? throw new InvalidOperationException("no public IChaosPlugin type");
            var instance = (IChaosPlugin)Activator.CreateInstance(type)!;
            ctx = new PluginContext(m);
            instance.Initialize(ctx);
            e.Context = alc;
            e.Instance = instance;
            e.PluginContext = ctx;
            e.Session = new PluginSession(ctx);
            e.Error = null;
            e.StackWarned = false;
            Host.Log($"loaded {m.InternalName} {m.Version}");
            SyncTextureSwap();
        }
        catch (Exception ex)
        {
            ctx?.Memory.Release();
            alc?.ReleaseTextures();
            e.Error = (ex is TargetInvocationException { InnerException: { } inner } ? inner : ex).Message;
            Host.Log($"{m.InternalName}: load failed: {ex}");
            alc?.Unload();
            SyncTextureSwap();
        }
        Publish();
    }

    public static void Unload(PluginEntry e)
    {
        if (e.Instance == null)
            return;
        var retired = new RetiredPlugin(e.InternalName, e.Instance, e.PluginContext, e.Context, e.Session);
        e.Instance = null;
        e.PluginContext = null;
        e.Context = null;
        e.Session = null;
        Publish();
        // No handler starts after Stop. One still running finishes first, without the render thread waiting for it.
        if (retired.Session == null || retired.Session.Stop())
        {
            Finish(retired);
            return;
        }
        Host.Log($"{retired.Name}: a window message handler is still running; unload finishes on a later frame");
        Retiring.Add(retired);
    }

    private static readonly List<RetiredPlugin> Retiring = new();

    // Render thread, once per frame.
    public static void FinishRetired()
    {
        for (var i = Retiring.Count - 1; i >= 0; i--)
        {
            if (Retiring[i].Session?.Idle == false)
                continue;
            var r = Retiring[i];
            Retiring.RemoveAt(i);
            Finish(r);
        }
    }

    private static void Finish(RetiredPlugin r)
    {
        // Dispose first, so anything the plugin's own workers apply during Dispose is still released.
        try { r.Instance.Dispose(); }
        catch (Exception ex) { Host.Log($"{r.Name}: Dispose threw: {ex.Message}"); }
        try { r.Context?.Memory.Release(); }
        catch (Exception ex) { Host.Log($"{r.Name}: memory release threw: {ex.Message}"); }
        try
        {
            var left = r.Alc?.ReleaseTextures() ?? 0;
            if (left > 0)
                Host.Log($"{r.Name}: freed {left} texture(s) or texture swap(s) it did not dispose");
        }
        catch (Exception ex) { Host.Log($"{r.Name}: texture release threw: {ex.Message}"); }
        r.Alc?.Unload();
        Host.Log($"unloaded {r.Name}");
    }

    public static void Fault(PluginEntry e, Exception ex)
    {
        Host.Log($"{e.InternalName}: stopped after an error: {ex}");
        e.SettingsOpen = false;
        Unload(e);
        e.Error = "Stopped after an error: " + ex.Message;
        SyncTextureSwap();
        Notifications.Add("Plugin stopped", $"{e.Display.Name}: {ex.Message}", NotifyKind.Error);
    }

    // Name of the plugin whose code is on the exception's stack, for errors raised on plugin threads.
    public static string? OwnerOf(Exception? ex)
    {
        for (var x = ex; x != null; x = x.InnerException)
            foreach (var f in new StackTrace(x, false).GetFrames())
                if (f.GetMethod()?.DeclaringType?.Assembly is { } asm && AssemblyLoadContext.GetLoadContext(asm) is PluginLoadContext ctx)
                    return ctx.Name is { } n && n.StartsWith("plugin:", StringComparison.Ordinal) ? n[7..] : ctx.Name;
        return null;
    }

    private static readonly Dictionary<string, string> SavedErrors = new(StringComparer.OrdinalIgnoreCase);
    private static bool _errorsSaved, _errorSaveLogged;
    private static long _errorsRetryAt;

    private static string ErrorsPath => Path.Combine(Host.HomeDir, "plugin-errors.json");

    // The launcher shows these on its Plugins line. Render thread, once per frame; writes only on change.
    public static void SaveErrorsIfChanged()
    {
        var changed = !_errorsSaved;
        var count = 0;
        foreach (var e in Entries.Values)
        {
            if (e.Error == null)
                continue;
            count++;
            if (!SavedErrors.TryGetValue(e.InternalName, out var saved) || saved != e.Error)
                changed = true;
        }
        if ((!changed && count == SavedErrors.Count) || Environment.TickCount64 < _errorsRetryAt)
            return;
        var errors = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var e in Entries.Values)
            if (e.Error != null)
                errors[e.InternalName] = e.Error;
        try
        {
            File.WriteAllText(ErrorsPath + ".tmp", JsonSerializer.Serialize(errors, Json.Options));
            File.Move(ErrorsPath + ".tmp", ErrorsPath, overwrite: true);
        }
        catch (Exception ex)
        {
            // SavedErrors keeps the last written state, so this is tried again after a pause; logged once per failure streak.
            if (!_errorSaveLogged)
                Host.Log("plugin-errors.json could not be saved: " + ex.Message);
            _errorSaveLogged = true;
            _errorsRetryAt = Environment.TickCount64 + 5000;
            return;
        }
        _errorsSaved = true;
        _errorSaveLogged = false;
        SavedErrors.Clear();
        foreach (var (k, v) in errors)
            SavedErrors[k] = v;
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
        catch (Exception)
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
            if (!File.Exists(StatePath))
                return;
            var s = JsonSerializer.Deserialize<PluginState>(File.ReadAllText(StatePath), Json.Options) ?? new PluginState();
            s.Enabled = (s.Enabled ?? new List<string>()).Where(n => !string.IsNullOrEmpty(n)).ToList();
            s.TextureSwap = (s.TextureSwap ?? new List<string>()).Where(n => !string.IsNullOrEmpty(n)).ToList();
            s.TestingPlugins = (s.TestingPlugins ?? new List<string>()).Where(n => !string.IsNullOrEmpty(n)).ToList();
            var profiles = new Dictionary<string, List<string>>(StringComparer.OrdinalIgnoreCase);
            foreach (var (name, list) in s.Profiles ?? new Dictionary<string, List<string>>())
                if (list != null)
                    profiles[name] = list.Where(n => !string.IsNullOrEmpty(n)).ToList();
            s.Profiles = profiles;
            var keys = new Dictionary<string, List<string>>(StringComparer.OrdinalIgnoreCase);
            foreach (var (name, list) in s.TextureKeys ?? new Dictionary<string, List<string>>())
                if (!string.IsNullOrEmpty(name) && list?.Where(t => !string.IsNullOrEmpty(t)).ToList() is { Count: > 0 } clean)
                    keys[name] = clean;
            s.TextureKeys = keys;
            State = s;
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
