using System.Globalization;

namespace ChaosGate;

internal static partial class Installer
{
    internal sealed record UpdatedRow(string Name, string Versions, string When, string Changes);

    private static List<UpdatedRow> _updated = new();
    private static (int Scan, string Search, string Tag) _updatedKey = (-1, "", "");

    private static void DrawUpdated(string[] tags)
    {
        var key = (PluginManager.ScanCount, _search, tags[_tag]);
        if (key != _updatedKey)
        {
            _updatedKey = key;
            _updated = UpdatedRows(PluginManager.State.Updated,
                name => PluginManager.Entries.TryGetValue(name, out var e) && Matches(e, tags) ? e.Installed : null);
        }
        if (_updated.Count == 0)
            return;
        Ui.Spacing();
        Ui.SeparatorText("Recently updated");
        Ui.PushFont(Font.Body, CardTextSize);
        foreach (var r in _updated)
        {
            Heading(r.Name);
            Ui.SameLine(0, 10 * Z);
            Ui.TextDisabled(r.Versions);
            Ui.PushFont(Font.Mono, CardMetaSize);
            SameLineRight(Ui.CalcTextSize(r.When).X);
            Ui.TextDisabled(r.When);
            Ui.PopFont();
            if (r.Changes.Length > 0)
                Ui.TextWrapped(r.Changes);
            Ui.Spacing();
        }
        Ui.PopFont();
    }

    // Uninstalled plugins are left out: the text comes from the installed copy's changelog.
    internal static List<UpdatedRow> UpdatedRows(IEnumerable<PluginUpdate> updates, Func<string, PluginManifest?> installed)
    {
        var rows = new List<UpdatedRow>();
        foreach (var u in updates)
            if (installed(u.InternalName) is { } m)
                rows.Add(new UpdatedRow(m.Name, $"{u.From} to {u.To}",
                    u.At.ToLocalTime().ToString("yyyy-MM-dd HH:mm", CultureInfo.InvariantCulture),
                    ChangesBetween(m.Changelog, u.From, u.To) ?? (m.Version == u.To ? m.Changelog : "")));
        return rows;
    }
}
