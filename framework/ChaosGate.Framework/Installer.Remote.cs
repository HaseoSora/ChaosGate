namespace ChaosGate;

internal static partial class Installer
{
    private static void RemoteBar()
    {
        if (!PluginManager.RemoteActive)
            return;
        Ui.BeginDisabled(PluginManager.Checking);
        if (Ui.Button("Check for updates"))
            PluginManager.CheckForUpdates();
        Ui.EndDisabled();
        if (PluginManager.RemoteStatus.Length > 0)
        {
            Ui.SameLine(0, 10);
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
        var official = e.Installed != null ? e.InstalledOfficial : e.OfferOfficial;
        if (official)
        {
            Widgets.Badge("OFFICIAL", T.Accent2);
            if (Ui.IsItemHovered())
                Ui.SetTooltip("Signed by ChaosGate. The files match the official release.");
        }
        else
        {
            Widgets.Badge("UNVERIFIED", T.TextDim);
            if (Ui.IsItemHovered())
                Ui.SetTooltip("Not signed by ChaosGate, or the files differ from the official release. Only use plugins from people you trust.");
        }
    }

    private static void DrawSources()
    {
        var state = PluginManager.State;
        Ui.SeparatorText("Plugin sources");
        var off = PluginManager.RemoteOff;
        Ui.BeginDisabled(off != null);
        var remote = state.RemoteSource && off == null;
        if (Ui.Checkbox("Official plugins from GitHub", ref remote))
        {
            state.RemoteSource = remote;
            PluginManager.SourcesChanged();
        }
        Ui.EndDisabled();
        if (Ui.IsItemHovered())
            Ui.SetTooltip(off ?? state.RemoteUrl);
        if (off != null)
        {
            Ui.SameLine(0, 10);
            Ui.TextDisabled(off);
        }
        Ui.BeginDisabled(!PluginManager.RemoteActive);
        var autoRemote = state.AutoUpdateRemote;
        if (Ui.Checkbox("Install official updates automatically", ref autoRemote))
        {
            state.AutoUpdateRemote = autoRemote;
            PluginManager.SaveState();
        }
        Ui.EndDisabled();
        var local = state.LocalSource;
        if (Ui.Checkbox("Local plugin folder (plugins-available)", ref local))
        {
            state.LocalSource = local;
            PluginManager.SourcesChanged();
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip(PluginManager.AvailableRoot);
    }
}
