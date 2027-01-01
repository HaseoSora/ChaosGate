using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;

namespace ChaosGate;

internal enum CheckKind { UpToDate, Available, Manual, Refused, Failed }

// Detail: the technical reason for the log, when Message is a whole sentence for the player.
internal sealed record CheckResult(CheckKind Kind, string Message, AppRelease? Release = null, string? Detail = null);

internal enum TrialOutcome { Waiting, Confirmed, Failed }

internal sealed class UpdateState
{
    public string Phase { get; set; } = "";
    public string From { get; set; } = "";
    public string To { get; set; } = "";
    public DateTime Started { get; set; }
    public string Previous { get; set; } = "";
    public string SkipAuto { get; set; } = "";
    // Why SkipAuto was set: "start", "install" or "back"; empty in files of older versions.
    public string SkipWhy { get; set; } = "";
    public string Message { get; set; } = "";
    public List<string> Moves { get; set; } = new();
    public List<string> NewFiles { get; set; } = new();
    public int TrialStarts { get; set; }
}

// Self-update of the ChaosGate folder. Files in use (the running exe and dll) can be renamed but not overwritten,
// so the old files are moved into data\update\previous and the new ones moved in; the previous copy is the rollback.
internal sealed class AppUpdater
{
    public const string UnreachableText = "Could not reach GitHub. Check your connection and try again.";
    public const string DefaultReleaseUrl = "https://" + PluginSignature.ReleaseHome + "latest/download/" + AppReleases.ManifestName;
    public const string DefaultBetaUrl = "https://" + PluginSignature.ReleaseHome + "download/" + AppReleases.Beta + "/" + AppReleases.ManifestName;

    public const string Applying = "applying", Trial = "trial", Ok = "ok", Restoring = "restoring", Restored = "restored";

    private static readonly string[] OwnedDirs = { "bridge", "framework", "overlay" };
    // Discord lists ChaosGate.exe as another game, so the launcher runs as "ChaosGate Launcher.exe".
    // ChaosGate.exe stays for shortcuts and for older updaters, which restart it by that name.
    public const string ExeName = "ChaosGate Launcher.exe", LegacyExeName = "ChaosGate.exe";

    private static readonly string[] RootFiles = { ExeName, LegacyExeName, "ChaosGate.dll", "ChaosGate.deps.json", "ChaosGate.runtimeconfig.json", "ChaosGate.pdb" };
    // Without these the launcher can't start, and only a started launcher can finish or undo an update.
    // In the order a new version goes in: a runtimeconfig works with an older dll, not with a newer one.
    private static readonly string[] StartFiles = { "ChaosGate.runtimeconfig.json", "ChaosGate.deps.json", "ChaosGate.dll", LegacyExeName, ExeName };
    private static readonly string[] InUseChecks = { "overlay/chaosgate_overlay.dll", "framework/ChaosGate.Framework.dll", "bridge/ChaosGate.Bridge.exe" };

    public string AppDir { get; }
    public string HomeDir { get; }
    public string CurrentVersion { get; }
    public IReadOnlyList<string> Keys { get; }
    public string ReleaseUrl { get; set; } = DefaultReleaseUrl;
    public string BetaUrl { get; set; } = DefaultBetaUrl;
    // "ChaosGate test versions": also read the beta release and offer it when it is the highest.
    public bool Beta { get; set; }
    public string? DisabledReason { get; }
    public bool Enabled => DisabledReason == null;

    // The release file is also read for its overlay kill list when only self-updating is off (read-only folder).
    public bool CanFetch { get; }
    public SafetyList? FetchedSafety { get; private set; }

#if CHAOSGATE_TEST
    public int FailAfterMoves { get; set; } = -1;
    public bool CrashOnFailure { get; set; }
    public int FailAfterRestoreMoves { get; set; } = -1;
    public static int PlainSwaps, TwoRenames;
    public static bool NoLinks { get; set; }
    public static string? StopInSwap { get; set; }
    public Action? BeforeTrialKill { get; set; }
    public static bool OnWine { get; set; } = HasWine();
#else
    private static readonly bool OnWine = HasWine();
#endif

    private readonly Action<string> _log;

    public string UpdateDir => Path.Combine(HomeDir, "update");
    public string PreviousDir => Path.Combine(UpdateDir, "previous");
    public string StagingDir => Path.Combine(UpdateDir, "new");
    // Not data\downloads: the framework clears that folder at every game start.
    public string DownloadsDir => Path.Combine(UpdateDir, "downloads");
    private string OldDownloadsDir => Path.Combine(HomeDir, "downloads");
    private string StatePath => Path.Combine(UpdateDir, "state.json");
    private string PendingPath => Path.Combine(UpdateDir, "pending.json");
    private string InstalledPath => Path.Combine(UpdateDir, "installed.json");
    private string LockPath => Path.Combine(UpdateDir, "update.lock");

    public AppUpdater(string appDir, string homeDir, string currentVersion, IReadOnlyList<string> keys, bool officialBuild, Action<string>? log = null)
    {
        AppDir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(appDir));
        HomeDir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(homeDir));
        CurrentVersion = currentVersion;
        Keys = keys;
        _log = log ?? (_ => { });
        CanFetch = officialBuild && keys.Count > 0;
        if (!officialBuild)
            DisabledReason = "Updates are off in this build.";
        else if (keys.Count == 0)
            DisabledReason = "This build has no update key.";
        else if (!HomeDir.Equals(Path.Combine(AppDir, "data"), StringComparison.OrdinalIgnoreCase) || !CanWrite(AppDir)
                 || (Directory.Exists(HomeDir) && !CanWrite(HomeDir)))
            DisabledReason = "ChaosGate's folder is read-only. Update it by hand.";
    }

    internal static bool CanWrite(string dir)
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

    // ---- state ----

    public UpdateState LoadState()
    {
        try
        {
            if (File.Exists(StatePath))
            {
                // Shared read: the other launcher may be writing it at the same moment.
                using var f = new FileStream(StatePath, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
                var st = JsonSerializer.Deserialize<UpdateState>(f, PluginSignature.Json) ?? new UpdateState();
                st.Phase ??= "";
                st.From ??= "";
                st.To ??= "";
                st.Previous ??= "";
                st.SkipAuto ??= "";
                st.SkipWhy ??= "";
                st.Message ??= "";
                st.Moves = (st.Moves ?? new()).Where(m => m != null && AppReleases.ValidPath(m)).ToList();
                st.NewFiles = (st.NewFiles ?? new()).Where(m => m != null && AppReleases.ValidPath(m)).ToList();
                return st;
            }
        }
        catch (Exception ex)
        {
            _log("update state unreadable: " + ex.Message);
        }
        return new UpdateState();
    }

    private void SaveState(UpdateState s)
    {
        Directory.CreateDirectory(UpdateDir);
        var json = JsonSerializer.Serialize(s, PluginSignature.Json);
        var tmp = StatePath + "." + Guid.NewGuid().ToString("N")[..8] + ".tmp";
        for (var attempt = 0; ; attempt++)
        {
            try
            {
                File.WriteAllText(tmp, json);
                Flush(tmp);
                File.Move(tmp, StatePath, overwrite: true);
                return;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                if (attempt >= 5)
                {
                    TryDelete(tmp);
                    throw new IOException("could not save the update state: " + ex.Message, ex);
                }
                Thread.Sleep(100 * (attempt + 1));
            }
        }
    }

    /// <summary>Phases where files may be half moved; nothing else may move files until recovery has run.</summary>
    public static bool Unfinished(string phase) => phase is Applying or Restoring or Trial;

    public bool NeedsRepair => LoadState().Phase is Applying or Restoring;

    public bool HasState => File.Exists(StatePath);

    /// <summary>Set by RunTrialAsync when the new version confirmed while it was being stopped; it needs starting again.</summary>
    public bool TrialStoppedAfterConfirm { get; private set; }

    // A lock file, released by Windows if the process dies; held only while files move or the state changes phase.
    private FileStream Lock(TimeSpan wait)
    {
        Directory.CreateDirectory(UpdateDir);
        var clock = Stopwatch.StartNew();
        while (true)
        {
            try
            {
                return new FileStream(LockPath, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
            }
            catch (IOException) when (clock.Elapsed < wait)
            {
                Thread.Sleep(200);
            }
            catch (IOException)
            {
                throw new IOException("Another ChaosGate is updating. Try again in a moment.");
            }
        }
    }

    /// <summary>A folder or the data folder that is a link (junction, symlink) or on another drive; null when all is plain.</summary>
    public string? LinkProblem(IEnumerable<string> newFiles)
    {
        if (!string.Equals(Path.GetPathRoot(AppDir), Path.GetPathRoot(HomeDir), StringComparison.OrdinalIgnoreCase))
            return "The data folder";
        var dirs = new List<string> { "data", "data/update", "plugins-available" };
        dirs.AddRange(OwnedDirs);
        foreach (var rel in newFiles)
        {
            var parts = rel.Split('/');
            for (var i = 1; i < parts.Length; i++)
                dirs.Add(string.Join('/', parts.Take(i)));
        }
        foreach (var rel in dirs.Distinct(StringComparer.OrdinalIgnoreCase))
        {
            var full = Path.Combine(AppDir, rel.Replace('/', Path.DirectorySeparatorChar));
            if (Directory.Exists(full) && IsReparse(full))
                return $"The folder {rel}";
        }
        return IsReparse(AppDir) ? "The ChaosGate folder" : null;
    }

    // Untrusted is fine here: only the paths are used, each checked like a release path.
    private List<string> RecordPaths(string path)
    {
        try
        {
            if (!File.Exists(path))
                return new();
            return AppReleases.Parse(File.ReadAllBytes(path)).Files.Select(f => f.Path).Where(AppReleases.ValidPath).ToList();
        }
        catch (Exception ex)
        {
            _log($"{Path.GetFileName(path)} unreadable: {ex.Message}");
            return new();
        }
    }

    private AppRelease? LoadRecord(string path)
    {
        try
        {
            if (!File.Exists(path))
                return null;
            var r = AppReleases.Parse(File.ReadAllBytes(path));
            if (AppReleases.Check(r, Keys) is { } bad)
            {
                _log($"{Path.GetFileName(path)} ignored: {bad}");
                return null;
            }
            return r;
        }
        catch (Exception ex)
        {
            _log($"{Path.GetFileName(path)} unreadable: {ex.Message}");
            return null;
        }
    }

    public bool HasPrevious
    {
        get
        {
            var st = LoadState();
            return st.Phase == Ok && st.Previous.Length > 0 && AppReleases.Compare(st.To, CurrentVersion) == 0 && Directory.Exists(PreviousDir);
        }
    }

    public bool IsRunning(AppRelease r) => AppReleases.Compare(r.Version, CurrentVersion) == 0;

    /// <summary>The signed release this version was updated from; null for a copy that was unpacked by hand.</summary>
    public AppRelease? InstalledRelease() => LoadRecord(InstalledPath) is { } r && IsRunning(r) ? r : null;

    // ---- check and download ----

    public async Task<CheckResult> CheckAsync()
    {
        FetchedSafety = null;
        if (!CanFetch)
            return new CheckResult(CheckKind.Failed, DisabledReason!);
        var (main, problem) = await Fetch(ReleaseUrl, null).ConfigureAwait(false);
        // The kill list is taken from the main release only.
        FetchedSafety = main?.Safety;
        if (!Enabled)
            return new CheckResult(CheckKind.Failed, DisabledReason!);
        var result = problem ?? Evaluate(main!);
        if (!Beta)
            return result;
        var (beta, betaProblem) = await Fetch(BetaUrl, AppReleases.Beta).ConfigureAwait(false);
        if (betaProblem != null)
        {
            if (!betaProblem.Message.StartsWith("HTTP 404", StringComparison.Ordinal))
                _log("test version check: " + (betaProblem.Detail ?? betaProblem.Message));
            return result;
        }
        return Pick(result, Evaluate(beta!));
    }

    /// <summary>The overlay kill list of the main release, unverified (the store checks it); null when it could not be read.</summary>
    public async Task<SafetyList?> FetchSafetyAsync()
    {
        if (!CanFetch)
            return null;
        try
        {
            var (main, problem) = await Fetch(ReleaseUrl, null).ConfigureAwait(false);
            if (problem != null)
                _log("overlay kill list not fetched: " + (problem.Detail ?? problem.Message));
            return main?.Safety;
        }
        catch (Exception ex)
        {
            _log("overlay kill list not fetched: " + ex.Message);
            return null;
        }
    }

    /// <summary>The higher offer of the main and the beta result; otherwise the main result, unless only the beta check worked.</summary>
    public static CheckResult Pick(CheckResult main, CheckResult beta)
    {
        if (beta.Kind == CheckKind.Available && (main.Kind != CheckKind.Available || AppReleases.Compare(beta.Release!.Version, main.Release!.Version) > 0))
            return beta;
        if (main.Kind is CheckKind.Failed or CheckKind.Refused && beta.Kind == CheckKind.UpToDate)
            return beta;
        return main;
    }

    // A release file from url; it must be of the expected channel, so one channel's file never stands in for the other's.
    private static async Task<(AppRelease? Release, CheckResult? Problem)> Fetch(string url, string? channel)
    {
        byte[] bytes;
        try
        {
            bytes = await RemoteHttp.GetBytes(url, AppReleases.MaxManifestBytes, TimeSpan.FromSeconds(15)).ConfigureAwait(false);
        }
        catch (IOException ex)
        {
            return (null, new CheckResult(CheckKind.Failed, ex.Message));
        }
        catch (HttpRequestException ex)
        {
            return (null, new CheckResult(CheckKind.Failed, UnreachableText, Detail: ex.Message));
        }
        AppRelease r;
        try
        {
            r = AppReleases.Parse(bytes);
        }
        catch (JsonException)
        {
            return (null, new CheckResult(CheckKind.Refused, "update information is unreadable"));
        }
        if (r.Channel != channel)
            return (null, new CheckResult(CheckKind.Refused, "the release file is for another update channel"));
        return (r, null);
    }

    public CheckResult Evaluate(AppRelease r)
    {
        if (r.Format != AppReleases.Format)
            return new CheckResult(CheckKind.Manual, "Download the newest ChaosGate by hand, this version can't read it: github.com/dotChaosGate/ChaosGate/releases");
        if (AppReleases.Check(r, Keys) is { } bad)
            return new CheckResult(CheckKind.Refused, bad);
        if (!PluginSignature.AppUrl(r.DownloadUrl) || !AppReleases.DownloadFitsChannel(r))
            return new CheckResult(CheckKind.Refused, "download address is not allowed");
        if (AppReleases.Compare(r.Version, CurrentVersion) <= 0)
            return new CheckResult(CheckKind.UpToDate, "Up to date.", r);
        if (r.MinVersion.Length > 0 && AppReleases.Compare(CurrentVersion, r.MinVersion) < 0)
            return new CheckResult(CheckKind.Manual, $"Download ChaosGate {r.Version} by hand, this version can't update to it: github.com/dotChaosGate/ChaosGate/releases", r);
        return new CheckResult(CheckKind.Available, OfferText(r), r);
    }

    /// <summary>A test version offered while test versions are off is dropped.</summary>
    public static CheckResult ForSetting(CheckResult r, bool beta) =>
        r.Kind == CheckKind.Available && r.Release != null && AppReleases.IsBeta(r.Release) && !beta ? new CheckResult(CheckKind.UpToDate, "Up to date.") : r;

    /// <summary>With the update state, also says when this version went wrong before.</summary>
    public static string OfferText(AppRelease r, UpdateState? state = null)
    {
        var text = $"ChaosGate {r.Version} is available" + (AppReleases.IsBeta(r) ? " (testing version)." : ".");
        if (state == null || state.SkipAuto.Length == 0 || AppReleases.Compare(state.SkipAuto, r.Version) != 0)
            return text;
        return text + state.SkipWhy switch
        {
            "start" => " It did not start last time.",
            "install" => " It did not install last time.",
            "back" => " Last time, you went back to the older version.",
            _ => " Last time, ChaosGate went back to the older version.",
        };
    }

    /// <summary>Downloads and checks the package, unpacked into data\update\new. Throws IOException with the reason,
    /// OperationCanceledException when cancelled.</summary>
    public async Task<string> DownloadAsync(AppRelease r, IProgress<(long Done, long Total)>? progress = null, CancellationToken cancel = default)
    {
        if (!Enabled)
            throw new IOException(DisabledReason);
        if (Evaluate(r).Kind != CheckKind.Available)
            throw new IOException("this release can't be installed");
        Directory.CreateDirectory(DownloadsDir);
        var zip = Path.Combine(DownloadsDir, $"ChaosGate-{r.Version}-{Guid.NewGuid().ToString("N")[..8]}.zip");
        try
        {
            await GetFile(r.DownloadUrl, zip, r.Size, progress, cancel).ConfigureAwait(false);
            if (AppReleases.ExtractChecked(zip, r, StagingDir) is { } bad)
                throw new IOException(bad);
            return StagingDir;
        }
        catch (HttpRequestException ex)
        {
            throw new IOException(UnreachableText, ex);
        }
        finally
        {
            TryDelete(zip);
        }
    }

    // The package download gives up when no bytes arrive for this long, not after a fixed total time.
    public TimeSpan DownloadStall { get; set; } = TimeSpan.FromSeconds(30);
    public TimeSpan DownloadLimit { get; set; } = TimeSpan.FromMinutes(20);

    private static readonly Lazy<HttpClient> Http = new(() =>
    {
        var handler = new SocketsHttpHandler
        {
            AllowAutoRedirect = false,
            AutomaticDecompression = System.Net.DecompressionMethods.None,
            UseCookies = false,
            ConnectTimeout = TimeSpan.FromSeconds(10),
            PooledConnectionLifetime = TimeSpan.FromMinutes(5),
        };
        var c = new HttpClient(handler) { Timeout = Timeout.InfiniteTimeSpan };
        c.DefaultRequestHeaders.UserAgent.Add(new System.Net.Http.Headers.ProductInfoHeaderValue("ChaosGate", RemoteHttp.UserAgentVersion));
        return c;
    });

    // Same address checks and size cap as RemoteHttp.GetFile; redirects are followed by hand so every hop is checked.
    private async Task GetFile(string url, string path, long cap, IProgress<(long Done, long Total)>? progress, CancellationToken cancel)
    {
        if (!Uri.TryCreate(url, UriKind.Absolute, out var uri))
            throw new IOException("not a valid address");
        using var stall = new CancellationTokenSource();
        using var overall = new CancellationTokenSource(DownloadLimit);
        using var any = CancellationTokenSource.CreateLinkedTokenSource(cancel, stall.Token, overall.Token);
        await using var into = new FileStream(path, FileMode.Create, FileAccess.Write);
        try
        {
            for (var hop = 0; hop < 6; hop++)
            {
                if (!(hop == 0 ? PluginSignature.AllowedUrl(uri) : PluginSignature.AllowedHop(uri)))
                    throw new IOException($"address not allowed ({uri.Scheme}://{uri.Host})");
                stall.CancelAfter(DownloadStall);
                using var req = new HttpRequestMessage(HttpMethod.Get, uri);
                using var resp = await Http.Value.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, any.Token).ConfigureAwait(false);
                var code = (int)resp.StatusCode;
                if (code is 301 or 302 or 303 or 307 or 308)
                {
                    var loc = resp.Headers.Location ?? throw new IOException("redirect without a target");
                    uri = loc.IsAbsoluteUri ? loc : new Uri(uri, loc);
                    continue;
                }
                if (code == 404)
                    throw new RemoteHttp.NotFoundException($"HTTP 404 from {uri.Host}");
                if (code != 200)
                    throw new IOException($"HTTP {code} from {uri.Host}");
                var length = resp.Content.Headers.ContentLength;
                if (length > cap)
                    throw new IOException($"file is larger than {cap / 1024} KB");
                var total = Math.Max(1, length ?? cap);
                await using var body = await resp.Content.ReadAsStreamAsync(any.Token).ConfigureAwait(false);
                var buf = new byte[81920];
                long done = 0;
                var shown = -1;
                while (true)
                {
                    stall.CancelAfter(DownloadStall);
                    var n = await body.ReadAsync(buf, any.Token).ConfigureAwait(false);
                    if (n == 0)
                        break;
                    done += n;
                    if (done > cap)
                        throw new IOException($"file is larger than {cap / 1024} KB");
                    await into.WriteAsync(buf.AsMemory(0, n), any.Token).ConfigureAwait(false);
                    var percent = (int)(Math.Min(done, total) * 100 / total);
                    if (percent != shown)
                    {
                        shown = percent;
                        progress?.Report((done, total));
                    }
                }
                return;
            }
            throw new IOException("too many redirects");
        }
        catch (OperationCanceledException) when (stall.IsCancellationRequested && !cancel.IsCancellationRequested)
        {
            throw new IOException($"the download stopped, no data for {DownloadStall.TotalSeconds:0} s");
        }
        catch (OperationCanceledException) when (overall.IsCancellationRequested && !cancel.IsCancellationRequested)
        {
            throw new IOException($"took longer than {DownloadLimit.TotalMinutes:0} minutes");
        }
    }

    // ---- apply ----

    /// <summary>Paths in use by the game or the bridge, which must not be swapped.</summary>
    public IEnumerable<string> FilesInUse()
    {
        foreach (var rel in InUseChecks)
            if (File.Exists(Full(rel)) && InUse(Full(rel)))
                yield return rel;
    }

    private static bool InUse(string path)
    {
        try
        {
            using var f = new FileStream(path, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
            return false;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return true;
        }
    }

    /// <summary>Swaps in the checked files from staging. On any error the old files are put back and IOException is thrown.</summary>
    public void Apply(AppRelease r, string staging, Func<bool> gameRunning)
    {
        if (!Enabled)
            throw new IOException(DisabledReason);
        using var held = Lock(TimeSpan.FromSeconds(5));
        var state = LoadState();
        if (Unfinished(state.Phase))
            throw new IOException("An earlier update is not finished. Restart ChaosGate first.");
        if (gameRunning())
            throw new IOException("Close the game before updating ChaosGate.");
        if (FilesInUse().FirstOrDefault() is { } inUse)
            throw new IOException($"{inUse} is in use. Close the game before updating ChaosGate.");
        if (AppReleases.Check(r, Keys) is { } bad)
            throw new IOException(bad);
        if (LinkProblem(r.Files.Select(f => f.Path)) is { } link)
            throw new IOException($"{link} is a link or on another drive. Update by hand.");
        if (PluginSignature.TreeHash(staging) != r.TreeSha256)
            throw new IOException("the unpacked files changed after the check");

        var moves = PlanMoves(r.Files.Select(f => f.Path), LoadRecord(InstalledPath));
        // The old rollback copy is given up before it is deleted, so a half-deleted copy is never offered for Go back.
        // If it can't be removed it would mix two versions: stop before anything moves.
        if (state.Previous.Length > 0)
        {
            state.Previous = "";
            SaveState(state);
        }
        ForceDeleteDir(PreviousDir);
        if (OnWine)
            MoveAside(PreviousDir);
        if (Directory.Exists(PreviousDir))
            throw new IOException("The old rollback copy in data\\update\\previous could not be removed. Delete it and try again.");
        Directory.CreateDirectory(PreviousDir);
        CleanFailed();
        foreach (var f in r.Files)
            Flush(Path.Combine(staging, f.Path));

        File.WriteAllText(PendingPath, AppReleases.Serialize(r));
        state.Phase = Applying;
        state.From = CurrentVersion;
        state.To = r.Version;
        state.Started = DateTime.UtcNow;
        state.Previous = CurrentVersion;
        state.Message = "";
        state.Moves = moves;
        state.NewFiles = r.Files.Select(f => f.Path).ToList();
        state.TrialStarts = 0;
        SaveState(state);

        var count = 0;
        _log($"update {state.From} -> {state.To}: {moves.Count} files out, {r.Files.Count} in");
        try
        {
            foreach (var rel in moves.Where(m => StartRank(m) < 0))
                Move(Full(rel), Path.Combine(PreviousDir, rel), ref count);
            foreach (var f in r.Files.Where(f => StartRank(f.Path) < 0))
                Move(Path.Combine(staging, f.Path), Full(f.Path), ref count);
            // Each start file is swapped, not moved out first, so a stop between two moves leaves a launcher that starts.
            foreach (var f in r.Files.Where(f => StartRank(f.Path) >= 0).OrderBy(f => StartRank(f.Path)))
                if (moves.Contains(f.Path, StringComparer.OrdinalIgnoreCase))
                    Move(Path.Combine(staging, f.Path), Full(f.Path), ref count, Path.Combine(PreviousDir, f.Path));
                else
                    Move(Path.Combine(staging, f.Path), Full(f.Path), ref count);
            foreach (var rel in moves.Where(m => StartRank(m) >= 0 && !r.Files.Any(f => f.Path.Equals(m, StringComparison.OrdinalIgnoreCase))))
                Move(Full(rel), Path.Combine(PreviousDir, rel), ref count);

            var placed = r.Files.Select(f => AppReleases.Describe(AppDir, f.Path));
            if (AppReleases.FilesTreeHash(placed) != r.TreeSha256)
                throw new IOException("installed files do not match the release");
            state.Phase = Trial;
            SaveState(state);
            _log($"update: all files in place after {(DateTime.UtcNow - state.Started).TotalSeconds:0} s");
        }
        catch (Exception ex)
        {
#if CHAOSGATE_TEST
            if (CrashOnFailure)
                throw;
#endif
            _log("update failed, restoring: " + ex);
            state.SkipAuto = r.Version;
            state.SkipWhy = "install";
            try
            {
                FinishRestore(state, "");
            }
            catch (Exception rex)
            {
                _log("restore after failed update: " + rex);
                throw new IOException("The update failed and could not be undone yet. Restart ChaosGate to finish it.", ex);
            }
            throw new IOException("The update failed and was undone: " + ex.Message, ex);
        }
        finally
        {
            DeleteDir(staging);
        }
    }

    private static int StartRank(string rel) => Array.FindIndex(StartFiles, f => f.Equals(rel, StringComparison.OrdinalIgnoreCase));

    /// <summary>Existing files the new version replaces or that belong to ChaosGate: they move to the rollback copy.</summary>
    public List<string> PlanMoves(IEnumerable<string> newFiles, AppRelease? installed)
    {
        var set = ManagedSet(newFiles.Concat(installed?.Files.Select(f => f.Path) ?? Enumerable.Empty<string>()));
        return set.Where(rel => File.Exists(Full(rel))).OrderBy(x => x, StringComparer.Ordinal).ToList();
    }

    // Listed files, every file in bridge/framework/overlay, the launcher's own root files, and each bundled
    // plugin folder as a whole. data\ and other people's plugin folders are never part of it.
    private HashSet<string> ManagedSet(IEnumerable<string> listed)
    {
        var set = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var plugins = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var rel in listed)
        {
            if (!AppReleases.ValidPath(rel))
                continue;
            set.Add(rel);
            var parts = rel.Split('/');
            if (parts.Length >= 3 && parts[0].Equals("plugins-available", StringComparison.OrdinalIgnoreCase))
                plugins.Add("plugins-available/" + parts[1]);
        }
        foreach (var dir in OwnedDirs.Concat(plugins))
            foreach (var rel in FilesUnder(dir))
                set.Add(rel);
        foreach (var f in RootFiles)
            set.Add(f);
        return set;
    }

    private IEnumerable<string> FilesUnder(string relDir)
    {
        var root = Full(relDir);
        if (!Directory.Exists(root) || IsReparse(root))
            yield break;
        var stack = new Stack<string>();
        stack.Push(root);
        while (stack.Count > 0)
        {
            var dir = stack.Pop();
            foreach (var sub in Directory.GetDirectories(dir))
                if (!IsReparse(sub))
                    stack.Push(sub);
            foreach (var file in Directory.GetFiles(dir))
                if (!IsReparse(file))
                {
                    var rel = Path.GetRelativePath(AppDir, file).Replace('\\', '/');
                    if (AppReleases.ValidPath(rel))
                        yield return rel;
                }
        }
    }

    private static bool IsReparse(string path) => (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;

    private string Full(string rel) => Path.Combine(AppDir, rel.Replace('/', Path.DirectorySeparatorChar));

    // keep: where the file now at "to" goes.
    private void Move(string from, string to, ref int count, string? keep = null)
    {
#if CHAOSGATE_TEST
        if (FailAfterMoves >= 0 && count >= FailAfterMoves)
            throw new IOException("test failure after " + count + " moves");
#endif
        // Logged first: a stop in the middle shows the file it stopped at.
        _log("update: " + Path.GetRelativePath(AppDir, to).Replace('\\', '/'));
        if (keep != null)
            SwapRetry(from, to, keep);
        else
            MoveRetry(from, to);
        count++;
    }

    // Puts "from" in place of "to", which goes to "keep". When it throws, the old "to" is in place.
    private static void SwapRetry(string from, string to, string keep)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(keep)!);
        for (var attempt = 0; ; attempt++)
        {
            Thread.Sleep(150 * attempt);
            // Wine never renames over a running exe or a loaded dll, and the hard link to one can't be deleted again.
            if (!OnWine || !InUse(to))
            {
                if (Swap(from, to, keep))
                    return;
                PutBack(keep, to);
                if (attempt < 2)
                    continue;
            }
            // Those and drives without hard links need two moves. A rename to its own name fails while another program holds the file.
            try
            {
                File.Move(from, from, overwrite: true);
                File.Move(to, keep, overwrite: true);
#if CHAOSGATE_TEST
                if (StopInSwap == Path.GetFileName(to))
                    throw new InvalidOperationException("stopped inside the swap of " + StopInSwap);
#endif
                File.Move(from, to);
#if CHAOSGATE_TEST
                PlainSwaps++;
#endif
                return;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                PutBack(keep, to);
                if (attempt >= 6)
                    throw;
            }
        }
    }

    private static void PutBack(string keep, string to)
    {
        if (File.Exists(to) || !File.Exists(keep))
            return;
        try
        {
            MoveRetry(keep, to);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            File.Copy(keep, to);
        }
    }

    private static bool Swap(string from, string to, string keep)
    {
#if CHAOSGATE_TEST
        if (NoLinks)
            return false;
#endif
        // Windows refuses to overwrite a running exe unless the file has a second name.
        if (CreateHardLinkW(keep, to, IntPtr.Zero))
        {
            try
            {
                File.Move(from, to, overwrite: true);
                return true;
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                // A loaded dll is only replaced by a POSIX rename (NTFS, from Windows 10 1709).
                if (RenameOver(from, to))
                    return true;
                TryDelete(keep);
            }
        }
        // Two renames in one call: a stop between them leaves "to" missing.
        if (!ReplaceFileW(to, from, keep, ReplaceIgnoreMergeErrors | ReplaceIgnoreAclErrors, IntPtr.Zero, IntPtr.Zero))
            return false;
#if CHAOSGATE_TEST
        TwoRenames++;
#endif
        // ReplaceFile also carries the old file's download mark over.
        TryDelete(to + ":Zone.Identifier");
        return true;
    }

    private static bool RenameOver(string from, string to)
    {
        const uint delete = 0x10000, synchronize = 0x100000, openExisting = 3;
        const int fileRenameInfoEx = 22, replaceIfExists = 1, posixSemantics = 2;
        using var file = CreateFileW(from, delete | synchronize, FileShare.ReadWrite | FileShare.Delete, IntPtr.Zero, openExisting, 0, IntPtr.Zero);
        if (file.IsInvalid)
            return false;
        // FILE_RENAME_INFO: flags, root handle, name length in bytes, name.
        var name = System.Text.Encoding.Unicode.GetBytes(Path.GetFullPath(to));
        var lengthAt = IntPtr.Size * 2;
        var info = new byte[lengthAt + 4 + name.Length + 2];
        BitConverter.TryWriteBytes(info, replaceIfExists | posixSemantics);
        BitConverter.TryWriteBytes(info.AsSpan(lengthAt), name.Length);
        name.CopyTo(info, lengthAt + 4);
        return SetFileInformationByHandle(file, fileRenameInfoEx, info, info.Length);
    }

    // Renames can reach the disk before the contents do; after a power loss such a file is empty.
    private static void Flush(string path)
    {
        try
        {
            using var f = new FileStream(path, FileMode.Open, FileAccess.Write, FileShare.ReadWrite | FileShare.Delete);
            f.Flush(flushToDisk: true);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
    }

    private const uint ReplaceIgnoreMergeErrors = 2, ReplaceIgnoreAclErrors = 4;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CreateHardLinkW(string name, string existing, IntPtr security);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFileW(string name, uint access, FileShare share, IntPtr security, uint creation, uint flags, IntPtr template);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetFileInformationByHandle(SafeFileHandle file, int infoClass, byte[] info, int size);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool ReplaceFileW(string replaced, string replacement, string backup, uint flags, IntPtr exclude, IntPtr reserved);

    // Same volume, so this is a rename, which Windows allows for a running exe. Retries cover a virus scanner's brief hold.
    private static void MoveRetry(string from, string to)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(to)!);
        for (var attempt = 0; ; attempt++)
        {
            try
            {
                File.Move(from, to);
                return;
            }
            catch (IOException) when (attempt < 4 && File.Exists(from) && !File.Exists(to))
            {
                Thread.Sleep(150 * (attempt + 1));
            }
            catch (UnauthorizedAccessException) when (attempt < 4)
            {
                Thread.Sleep(150 * (attempt + 1));
            }
        }
    }

    // ---- restore ----

    /// <summary>Puts the rollback copy back and removes files only the newer version had. Files that were due to move
    /// but are not in the rollback copy were never moved, so they stay. The rollback copy is used up.</summary>
    private void RestoreFiles(IEnumerable<string> newFiles, IReadOnlyCollection<string> moves)
    {
        var failed = Path.Combine(UpdateDir, "failed-" + Guid.NewGuid().ToString("N")[..8]);
        var restored = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var count = 0;
        void Step()
        {
#if CHAOSGATE_TEST
            if (FailAfterRestoreMoves >= 0 && count >= FailAfterRestoreMoves)
                throw new IOException("test failure after " + count + " restore moves");
#endif
            count++;
        }
        if (Directory.Exists(PreviousDir))
        {
            var files = Directory.GetFiles(PreviousDir, "*", SearchOption.AllDirectories)
                .Select(f => Path.GetRelativePath(PreviousDir, f).Replace('\\', '/'))
                .Where(AppReleases.ValidPath)
                .OrderByDescending(StartRank).ThenBy(rel => rel, StringComparer.Ordinal);
            foreach (var rel in files)
            {
                Step();
                if (!File.Exists(Full(rel)))
                    MoveRetry(Path.Combine(PreviousDir, rel), Full(rel));
                else if (StartRank(rel) >= 0)
                    SwapRetry(Path.Combine(PreviousDir, rel), Full(rel), Path.Combine(failed, rel));
                else
                {
                    MoveRetry(Full(rel), Path.Combine(failed, rel));
                    Step();
                    MoveRetry(Path.Combine(PreviousDir, rel), Full(rel));
                }
                restored.Add(rel);
            }
        }
        var planned = new HashSet<string>(moves, StringComparer.OrdinalIgnoreCase);
        foreach (var rel in newFiles.Where(AppReleases.ValidPath))
            if (!restored.Contains(rel) && !planned.Contains(rel) && File.Exists(Full(rel)))
            {
                Step();
                MoveRetry(Full(rel), Path.Combine(failed, rel));
            }
        ForceDeleteDir(PreviousDir);
        RemoveEmptyDirs(newFiles.Concat(moves));
        ForceDeleteDir(failed);
    }

    // Owned folders and only the plugin folders this update touched; other people's empty folders stay.
    private void RemoveEmptyDirs(IEnumerable<string> touched)
    {
        var plugins = touched.Where(AppReleases.ValidPath).Select(rel => rel.Split('/'))
            .Where(p => p.Length >= 3 && p[0].Equals("plugins-available", StringComparison.OrdinalIgnoreCase))
            .Select(p => "plugins-available/" + p[1]).Distinct(StringComparer.OrdinalIgnoreCase);
        foreach (var root in OwnedDirs.Concat(plugins).Select(Full))
        {
            if (!Directory.Exists(root) || IsReparse(root))
                continue;
            foreach (var dir in Directory.GetDirectories(root, "*", SearchOption.AllDirectories).OrderByDescending(d => d.Length).Append(root))
                try
                {
                    if (!Directory.EnumerateFileSystemEntries(dir).Any())
                        Directory.Delete(dir);
                }
                catch (IOException)
                {
                }
                catch (UnauthorizedAccessException)
                {
                }
        }
    }

    // The version in NewFiles goes, the rollback copy comes back. Restoring is recorded first, so a crash here is
    // finished at the next start; RestoreFiles can run again on a half-done restore.
    private void FinishRestore(UpdateState state, string message)
    {
        if (state.Phase != Restoring)
        {
            state.Phase = Restoring;
            SaveState(state);
        }
        RestoreFiles(state.NewFiles, state.Moves);
        state.Message = message;
        state.Phase = Restored;
        state.Previous = "";
        state.Moves = new();
        state.NewFiles = new();
        SaveState(state);
        TryDelete(PendingPath);
    }

    /// <summary>After a trial start failed: back to the previous version, which is not installed automatically again.</summary>
    public void RestoreAfterFailedTrial()
    {
        using var held = Lock(TimeSpan.FromSeconds(30));
        var state = LoadState();
        if (state.Phase is not (Trial or Restoring))
            return;
        state.SkipAuto = state.To;
        state.SkipWhy = "start";
        FinishRestore(state, $"ChaosGate {state.To} did not start, so ChaosGate went back to {state.From}.");
    }

    /// <summary>Puts the previous version back on request. The caller restarts ChaosGate afterwards.</summary>
    public string RestorePrevious(Func<bool> gameRunning)
    {
        using var held = Lock(TimeSpan.FromSeconds(5));
        if (gameRunning())
            throw new IOException("Close the game first.");
        if (FilesInUse().FirstOrDefault() is { } inUse)
            throw new IOException($"{inUse} is in use. Close the game first.");
        var state = LoadState();
        if (Unfinished(state.Phase))
            throw new IOException("An earlier update is not finished. Restart ChaosGate first.");
        if (state.Phase != Ok || state.Previous.Length == 0 || AppReleases.Compare(state.To, CurrentVersion) != 0 || !Directory.Exists(PreviousDir))
            throw new IOException("There is no earlier version to go back to.");
        var current = RecordPaths(InstalledPath);
        if (LinkProblem(current) is { } link)
            throw new IOException($"{link} is a link or on another drive. Go back by hand.");
        var back = state.Previous;
        state.NewFiles = current;
        state.SkipAuto = CurrentVersion;
        state.SkipWhy = "back";
        state.From = CurrentVersion;
        state.To = back;
        FinishRestore(state, $"Went back to ChaosGate {back}.");
        TryDelete(InstalledPath);
        return back;
    }

    // ---- start-up and the trial start ----

    /// <summary>Run before the main window. True when an unfinished update was undone and this process must restart.
    /// Throws when the files could not be put back; updating stays blocked until a later call succeeds.</summary>
    public bool RecoverAtStartup()
    {
        FileStream gate;
        try
        {
            gate = Lock(TimeSpan.FromSeconds(30));
        }
        catch (UnauthorizedAccessException) when (!Unfinished(LoadState().Phase))
        {
            // A read-only folder with a finished update: nothing to put back.
            return false;
        }
        using var held = gate;
        DeleteDir(StagingDir);
        CleanFailed();
        try
        {
            foreach (var dir in new[] { DownloadsDir, OldDownloadsDir })
                if (Directory.Exists(dir))
                    foreach (var f in Directory.GetFiles(dir, "ChaosGate-*.zip"))
                        TryDelete(f);
        }
        catch (Exception)
        {
        }
        var state = LoadState();
        if (state.Phase == Ok && File.Exists(PendingPath))
            FinishInstalledRecord(state);
        if (state.Phase == Trial)
        {
            // The watchdog is gone (killed or a reboot). Three starts that never reached the window count as a failed start.
            state.TrialStarts++;
            SaveState(state);
            if (state.TrialStarts < 3)
                return false;
            _log($"ChaosGate {state.To} did not start up three times; restoring {state.From}");
            var back = state.Previous.Length > 0 ? state.Previous : state.From;
            state.SkipAuto = state.To;
            state.SkipWhy = "start";
            FinishRestore(state, $"ChaosGate {state.To} did not start, so ChaosGate went back to {back}.");
            return AppReleases.Compare(CurrentVersion, back) != 0;
        }
        if (state.Phase is not (Applying or Restoring))
            return false;
        // The rollback copy always holds state.Previous, the version every restore goes back to.
        var target = state.Previous.Length > 0 ? state.Previous : state.From;
        _log($"update {state.From} -> {state.To} was not finished ({state.Phase}, started {state.Started.ToLocalTime():HH:mm:ss}); restoring {target}");
        var message = state.Phase == Applying
            ? $"The update to ChaosGate {state.To} was interrupted, so ChaosGate went back to {target}."
            : $"Went back to ChaosGate {target}.";
        if (state.Phase == Applying)
        {
            state.SkipAuto = state.To;
            state.SkipWhy = "install";
            if (state.NewFiles.Count == 0)
                state.NewFiles = RecordPaths(PendingPath);
        }
        FinishRestore(state, message);
        _log($"update: {target} is back");
        return AppReleases.Compare(CurrentVersion, target) != 0;
    }

    /// <summary>Called once the main window is up. Returns a message to show, if any.</summary>
    public string? ConfirmStarted()
    {
        var state = LoadState();
        using var held = state.Phase == Trial ? Lock(TimeSpan.FromSeconds(10)) : null;
        if (held != null)
            state = LoadState();
        if (state.Phase == Trial && AppReleases.Compare(state.To, CurrentVersion) == 0)
        {
            state.Phase = Ok;
            state.Message = "";
            SaveState(state);
            try
            {
                if (File.Exists(PendingPath))
                    File.Move(PendingPath, InstalledPath, overwrite: true);
            }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                _log("installed record not written: " + ex.Message);
            }
            _log($"updated {state.From} -> {state.To}");
            return $"Updated to ChaosGate {CurrentVersion}.";
        }
        if (state.Message.Length > 0)
        {
            var msg = state.Message;
            state.Message = "";
            SaveState(state);
            return msg;
        }
        return null;
    }

    // Confirm saved "ok" but could not move pending.json. Only a record of the confirmed, running version is promoted;
    // anything else is left over from an apply that never started.
    private void FinishInstalledRecord(UpdateState state)
    {
        var pending = LoadRecord(PendingPath);
        try
        {
            if (pending != null && AppReleases.Compare(pending.Version, state.To) == 0 && AppReleases.Compare(state.To, CurrentVersion) == 0)
            {
                File.Move(PendingPath, InstalledPath, overwrite: true);
                _log($"installed record for {state.To} written at start-up");
            }
            else
            {
                File.Delete(PendingPath);
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            _log("installed record not written: " + ex.Message);
        }
    }

    public static TrialOutcome Judge(string phase, bool exited, TimeSpan elapsed, TimeSpan limit)
    {
        if (phase == Ok)
            return TrialOutcome.Confirmed;
        if (exited || elapsed > limit)
            return TrialOutcome.Failed;
        return TrialOutcome.Waiting;
    }

    /// <summary>Starts the new version and waits for it to confirm. On failure it is stopped and the old files are restored.</summary>
    public async Task<bool> RunTrialAsync(Func<Process?> start, TimeSpan limit)
    {
        Process? p = null;
        try
        {
            p = start();
        }
        catch (Exception ex)
        {
            _log("new version did not start: " + ex.Message);
        }
        var clock = Stopwatch.StartNew();
        using (p)
        {
            while (true)
            {
                var exited = p == null || p.HasExited;
                var outcome = Judge(LoadState().Phase, exited, clock.Elapsed, limit);
                if (outcome == TrialOutcome.Confirmed)
                    return true;
                if (outcome == TrialOutcome.Failed)
                {
                    _log(exited ? "new version exited before it started up" : "new version did not start up in time");
                    var stopped = false;
#if CHAOSGATE_TEST
                    BeforeTrialKill?.Invoke();
#endif
                    try
                    {
                        if (p != null && !p.HasExited)
                        {
                            // Only the launcher itself: a game it may have started is not ours to stop.
                            p.Kill();
                            p.WaitForExit(5000);
                            stopped = true;
                        }
                    }
                    catch (Exception ex)
                    {
                        _log("could not stop the new version: " + ex.Message);
                    }
                    // It may confirm between the last look and the kill; then the update stays.
                    if (LoadState().Phase != Ok)
                        RestoreAfterFailedTrial();
                    if (LoadState().Phase != Ok)
                        return false;
                    _log("new version confirmed while it was being stopped; keeping it");
                    TrialStoppedAfterConfirm = stopped;
                    return true;
                }
                await Task.Delay(250).ConfigureAwait(false);
            }
        }
    }

    // ---- helpers ----

    private static bool HasWine() => NativeLibrary.TryGetExport(NativeLibrary.Load("ntdll.dll"), "wine_get_version", out _);

    // The folder can hold a second name of the running exe, which Wine moves but does not delete. CleanFailed deletes it later.
    private void MoveAside(string dir)
    {
        try
        {
            if (Directory.Exists(dir))
                Directory.Move(dir, Path.Combine(UpdateDir, "failed-" + Guid.NewGuid().ToString("N")[..8]));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
    }

    private void CleanFailed()
    {
        try
        {
            if (Directory.Exists(UpdateDir))
                foreach (var d in Directory.GetDirectories(UpdateDir, "failed-*"))
                    ForceDeleteDir(d);
        }
        catch (Exception)
        {
        }
    }

    private static void ForceDeleteDir(string dir)
    {
        try
        {
            if (!Directory.Exists(dir))
                return;
            foreach (var f in Directory.GetFiles(dir, "*", SearchOption.AllDirectories))
                File.SetAttributes(f, FileAttributes.Normal);
            foreach (var d in Directory.GetDirectories(dir, "*", SearchOption.AllDirectories))
                File.SetAttributes(d, FileAttributes.Directory);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
        }
        DeleteDir(dir);
    }

    private static void DeleteDir(string dir)
    {
        try
        {
            if (Directory.Exists(dir))
                Directory.Delete(dir, true);
        }
        catch (IOException)
        {
        }
        catch (UnauthorizedAccessException)
        {
        }
    }

    private static void TryDelete(string file)
    {
        try
        {
            if (File.Exists(file))
                File.Delete(file);
        }
        catch (IOException)
        {
        }
        catch (UnauthorizedAccessException)
        {
        }
    }
}
