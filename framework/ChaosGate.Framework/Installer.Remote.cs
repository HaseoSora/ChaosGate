namespace ChaosGate;

internal static partial class Installer
{
    private static void RemoteBar()
    {
        if (!PluginManager.RemoteActive && PluginManager.State.Repos.Count == 0)
            return;
        Ui.BeginDisabled(PluginManager.Checking);
        if (Ui.Button("Check for updates"))
            PluginManager.CheckForUpdates();
        Ui.EndDisabled();
        if (PluginManager.RemoteStatus.Length > 0)
        {
            Ui.SameLine(0, 10 * Z);
            Ui.AlignTextToFramePadding();
            var failed = PluginManager.RemoteStatus.StartsWith("Update check failed", StringComparison.Ordinal);
            if (failed)
                Ui.TextColored(T.Warn, PluginManager.RemoteStatus);
            else
                Ui.TextDisabled(PluginManager.RemoteStatus);
        }
        Ui.Spacing();
    }

    private static void OriginBadge(PluginEntry e)
    {
        // Official is the normal case; only the exception gets a badge.
        var official = e.Installed != null ? e.InstalledOfficial : e.OfferOfficial;
        if (official)
            return;
        Ui.SameLine(0, 6 * Z);
        var third = e.Installed != null ? e.InstalledThirdPartyRepo : e.OfferIsThirdParty ? e.ThirdParty!.Host : null;
        if (third != null)
        {
            Widgets.Badge("THIRD-PARTY", T.Warn);
            if (Ui.IsItemHovered())
                Ui.SetTooltip(third);
            return;
        }
        Widgets.Badge("UNVERIFIED", T.TextDim);
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Not signed by ChaosGate, or the files differ from the official release. Only use plugins from people you trust.");
    }

    private static void TestingBadge(PluginEntry e)
    {
        var testing = e.Installed != null ? e.InstalledTesting : e.OfferIsRemote && e.Remote!.Testing;
        if (!testing)
            return;
        Ui.SameLine(0, 6 * Z);
        Widgets.Badge("TESTING", T.Warn);
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Signed, but less checked than a normal release.");
    }

    // Released and History come from the signed list, current or cached; nothing is shown for local copies.
    private static void ReleaseDetails(PluginManifest m)
    {
        if (PluginManager.ListedEntry(m) is not { } entry)
            return;
        if (!string.IsNullOrEmpty(entry.Released))
            Ui.TextDisabled($"Released {entry.Released}");
        if (entry.History is not { Count: > 0 } history)
            return;
        Ui.TextColored(T.Accent, "Earlier versions");
        foreach (var h in history.Take(8))
            Ui.TextWrapped($"{h.Version}" + (h.Released.Length > 0 ? $", {h.Released}" : "") + (h.Changelog.Length > 0 ? ": " + h.Changelog : ""));
    }

    private static void TestingOptIn(PluginEntry e)
    {
        if (!PluginManager.RemoteActive || !PluginManager.State.Testing)
            return;
        var opted = PluginManager.OptedIn(e.InternalName);
        var test = e.TestingRemote is { Verified: true } t ? t : null;
        if (test == null && !opted)
            return;
        if (Ui.Checkbox("Testing versions", ref opted))
            PluginManager.SetOptIn(e, opted);
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Offered only when newer than the normal version.");
        if (test != null && !opted && e.StableRemote is { Verified: true } s && SignedLists.CompareVersions(test.Entry.Version, s.Entry.Version) > 0)
        {
            Ui.SameLine(0, 10 * Z);
            Ui.TextDisabled($"{test.Entry.Version} available");
        }
    }

    private static void ReportButton(PluginEntry e)
    {
        var official = e.Installed != null ? e.InstalledOfficial : e.OfferOfficial;
        if (!official)
            return;
        if (e.Installed != null)
            Ui.SameLine();
        if (Ui.SmallButton("Report a problem"))
            PluginManager.OpenIssues();
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Opens the GitHub issues page");
    }

    private static void DrawSources()
    {
        var state = PluginManager.State;
        Ui.SeparatorText("Sources");
        var off = PluginManager.RemoteOff;
        Ui.BeginDisabled(off != null);
        var remote = state.RemoteSource && off == null;
        if (Ui.Checkbox("Official plugins from GitHub", ref remote))
        {
            state.RemoteSource = remote;
            PluginManager.SourcesChanged();
        }
        Ui.EndDisabled();
        if (off == null && Ui.IsItemHovered())
            Ui.SetTooltip(state.RemoteUrl);
        if (off != null)
        {
            Ui.SameLine(0, 10 * Z);
            Ui.TextDisabled(off);
        }
        Ui.BeginDisabled(!PluginManager.RemoteActive);
        var autoRemote = state.AutoUpdateRemote;
        if (Ui.Checkbox("Auto-install official updates", ref autoRemote))
        {
            state.AutoUpdateRemote = autoRemote;
            PluginManager.SaveState();
        }
        var testing = state.Testing;
        if (Ui.Checkbox("Testing versions", ref testing))
            PluginManager.SetTesting(testing);
        if (Ui.IsItemHovered())
            Ui.SetTooltip("May have bugs. Choose the plugins in their Details. A testing copy stays until a newer normal version is out.");
        Ui.EndDisabled();
        var local = state.LocalSource;
        if (Ui.Checkbox("Local plugin folder", ref local))
        {
            state.LocalSource = local;
            PluginManager.SourcesChanged();
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip(PluginManager.AvailableRoot);
        DrawRepos();
    }

    private const string RepoHint = "https://raw.githubusercontent.com/name/plugins/main/repo.json";
    private static string _newRepo = "";
    private static string? _repoError;

    private static void DrawRepos()
    {
        var repos = PluginManager.State.Repos;
        Ui.SeparatorText("Third-party repositories");
        string? remove = null;
        foreach (var url in repos)
        {
            Ui.PushId(url);
            if (Ui.SmallButton("Remove"))
                remove = url;
            Ui.SameLine(0, 8 * Z);
            Ui.Text(PluginManager.RepoName(url));
            if (Ui.IsItemHovered())
                Ui.SetTooltip(url);
            var status = PluginManager.RepoStatus(url);
            if (status.Length > 0)
            {
                Ui.SameLine(0, 10 * Z);
                if (status.StartsWith("Failed", StringComparison.Ordinal))
                    Ui.TextColored(T.Warn, status);
                else
                    Ui.TextDisabled(status);
            }
            Ui.PopId();
        }
        if (remove != null)
            PluginManager.RemoveRepo(remove);
        if (repos.Count < ThirdParty.MaxRepos)
        {
            Ui.SetNextItemWidth(MathF.Max(320 * Z, Ui.CalcTextSize(RepoHint).X + 16 * Z));
            var enter = Ui.InputTextWithHint("##newrepo", RepoHint, ref _newRepo, ThirdParty.MaxUrl, InputTextFlags.EnterReturnsTrue);
            Ui.SameLine(0, 6 * Z);
            if ((Ui.Button("Add") || enter) && _newRepo.Trim().Length > 0)
            {
                _repoError = PluginManager.AddRepo(_newRepo.Trim());
                if (_repoError == null)
                    _newRepo = "";
            }
        }
        if (_repoError != null)
            Ui.TextColored(T.Bad, _repoError);
        if (repos.Count > 0)
            Ui.TextColored(T.Warn, ThirdParty.Warning);
        if (PluginManager.ThirdPartyWaiting)
            Ui.TextDisabled(PluginManager.OfficialListPending ? "Waiting for the official plugin list." : "Third-party repositories need the official plugin list.");
    }
}
