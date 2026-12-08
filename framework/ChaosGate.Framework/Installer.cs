using System.Diagnostics;
using System.Numerics;
using System.Runtime.InteropServices;

namespace ChaosGate;

internal static unsafe partial class Installer
{
    private enum Page { Installed, All, Updates, Settings, About }
    private enum SettingsTab { General, Appearance, Profiles }

    private static readonly (Page Page, string Label)[] Nav =
    {
        (Page.Installed, "INSTALLED"), (Page.All, "ALL PLUGINS"), (Page.Updates, "UPDATES"),
        (Page.Settings, "SETTINGS"), (Page.About, "ABOUT"),
    };

    private static readonly (SettingsTab Tab, string Label)[] Tabs =
    {
        (SettingsTab.General, "GENERAL"), (SettingsTab.Appearance, "APPEARANCE"), (SettingsTab.Profiles, "PROFILES"),
    };

    private const float CardTitleSize = 16f, CardTextSize = 14f, CardMetaSize = 12f;

    private static readonly string[] SortModes = { "Name", "Status", "Author" };

    private static Page _page = Page.Installed;
    private static SettingsTab _tab = SettingsTab.General;
#if CHAOSGATE_TEST
    private static readonly (Page, SettingsTab)[] TestPages =
    {
        (Page.Installed, SettingsTab.General), (Page.Settings, SettingsTab.Appearance), (Page.Settings, SettingsTab.General),
        (Page.Settings, SettingsTab.Profiles), (Page.About, SettingsTab.General), (Page.All, SettingsTab.General),
    };
#endif
    private static string _search = "";
    private static string? _expanded;
    private static int _tag;
    private static string _newProfile = "";
    private static string? _confirmUninstall;
    private static string? _captionTheme;
    private static string _caption = "";

    public static volatile bool CapturingKey;
    private static long _saveAt;

    // Appearance sliders change every frame while dragged; write chaosgate.json once they settle.
    public static void SaveIfDue()
    {
        if (_saveAt == 0 || Environment.TickCount64 < _saveAt)
            return;
        _saveAt = 0;
        Style.Settings.Save();
    }

    private static FrameworkSettings S => Style.Settings;
    private static Theme T => Theme.Current;

    public static void Draw()
    {
        Ui.SetNextWindowSize(new Vector2(880, 580), Cond.FirstUseEver);
        Ui.SetNextWindowSizeConstraints(new Vector2(640, 380), new Vector2(4000, 4000));
        var open = true;
        if (Ui.Begin("ChaosGate###chaosgate-installer", ref open, WindowFlags.NoTitleBar | WindowFlags.NoCollapse | WindowFlags.NoScrollbar))
        {
#if CHAOSGATE_TEST
            var tp = Environment.GetEnvironmentVariable("CHAOSGATE_TEST_PAGE");
            if (tp != null && int.TryParse(tp, out var ti))
                (_page, _tab) = TestPages[ti % TestPages.Length];
            foreach (var te in PluginManager.Active)
                te.SettingsOpen = Environment.GetEnvironmentVariable("CHAOSGATE_TEST_SETTINGS") == "1";
#endif
            var winPos = Ui.WindowPos;
            var winSize = Ui.WindowSize;
            Header(winPos, winSize, ref open);

            Ui.BeginChild("##nav", new Vector2(190, 0), ChildFlags.Borders);
            DrawNav();
            Ui.EndChild();
            Ui.SameLine();
            Ui.BeginChild("##content", Vector2.Zero, ChildFlags.None);
            switch (_page)
            {
                case Page.Installed:
                case Page.All:
                case Page.Updates:
                    DrawList();
                    break;
                case Page.Settings:
                    DrawSettings();
                    break;
                case Page.About:
                    DrawAbout();
                    break;
            }
            Ui.EndChild();

            if (S.Decorations)
                Frame(winPos, winSize);
        }
        Ui.End();
        if (!open)
            Native.Api->SetMenuOpen(0);
    }

    private static void Header(Vector2 pos, Vector2 size, ref bool open)
    {
        const float strip = 20f, h = 84f;
        var right = pos.X + size.X;

        // Title strip, like the ALTIMIT desktop's app windows. Same captions as the launcher.
        ChaosGate.Draw.Gradient(pos, new Vector2(right, pos.Y + strip),
            Theme.Mix(T.Accent, T.Bg, 0.42f), Theme.Mix(T.Accent, T.Bg, 0.08f), Theme.Mix(T.Accent, T.Bg, 0.08f), Theme.Mix(T.Accent, T.Bg, 0.42f));
        ChaosGate.Draw.Line(new Vector2(pos.X, pos.Y + strip), new Vector2(right, pos.Y + strip), T.Border, 1f);
        if (_captionTheme != T.Name)
        {
            _captionTheme = T.Name;
            _caption = "CHAOSGATE  //  " + T.Name.ToUpperInvariant();
        }
        ChaosGate.Draw.TextSpaced(pos + new Vector2(10, 3), T.Accent2, _caption, 1.5f, Font.Mono, 12f);

        if (S.Decorations)
        {
            var wire = Theme.WithAlpha(T.Accent, 0.28f);
            var b = pos.Y + h;
            var t = pos.Y + strip + 6;
            for (var i = 0; i < 4; i++)
            {
                var x = right - 330 + i * 46;
                ChaosGate.Draw.Line(new Vector2(x, b), new Vector2(x + 150, t), wire, 1f);
            }
            ChaosGate.Draw.Line(new Vector2(right - 330, t + 18), new Vector2(right - 20, t + 18), wire, 1f);
            ChaosGate.Draw.Line(new Vector2(right - 250, b - 12), new Vector2(right - 20, b - 12), wire, 1f);
        }

        Brand.Emblem(pos + new Vector2(28, strip + 31), 46f, Environment.TickCount64 / 1000.0, T);

        ChaosGate.Draw.Text(pos + new Vector2(56, strip + 8), T.Text, "ChaosGate", Font.Display, 30f);
        ChaosGate.Draw.TextSpaced(pos + new Vector2(58, strip + 44), T.TextDim, "RE-FRAGMENTED // PLUGIN GATE", 2f, Font.Mono, 12f);

        var loaded = PluginManager.Active.Length;
        var installed = PluginManager.Entries.Values.Count(e => e.Installed != null);
        var stats = $"FRAMEWORK {Host.Version}   {loaded} ACTIVE   {installed} INSTALLED";
        Ui.PushFont(Font.Mono, 12f);
        var sw = Ui.CalcTextSize(stats).X;
        Ui.PopFont();
        ChaosGate.Draw.Text(new Vector2(right - sw - 36, pos.Y + 3), T.TextDim, stats, Font.Mono, 12f);

        ChaosGate.Draw.Line(new Vector2(pos.X, pos.Y + h), new Vector2(right, pos.Y + h), T.Border, 1f);
        ChaosGate.Draw.Line(new Vector2(pos.X, pos.Y + h + 1), new Vector2(pos.X + 140, pos.Y + h + 1), T.Accent, 2f);

        // Caption close button drawn like the launcher's: red fill on hover, thin X glyph.
        var closeMin = new Vector2(right - 32, pos.Y);
        var closeMax = new Vector2(right, pos.Y + strip);
        Ui.CursorScreenPos = closeMin;
        var clear = new Vector4(0, 0, 0, 0);
        Ui.PushStyleColor(StyleColor.Button, clear);
        Ui.PushStyleColor(StyleColor.ButtonHovered, clear);
        Ui.PushStyleColor(StyleColor.ButtonActive, clear);
        if (Ui.PlainButton("##close", closeMax - closeMin))
            open = false;
        var hovered = Ui.IsItemHovered();
        Ui.PopStyleColor(3);
        if (hovered)
            ChaosGate.Draw.RectFilled(closeMin, closeMax, Theme.Mix(T.Bad, T.Bg, 0.45f));
        var c = (closeMin + closeMax) * 0.5f;
        const float g = 4.5f;
        ChaosGate.Draw.Line(c + new Vector2(-g, -g), c + new Vector2(g, g), T.Text, 1.2f);
        ChaosGate.Draw.Line(c + new Vector2(-g, g), c + new Vector2(g, -g), T.Text, 1.2f);
        Ui.CursorScreenPos = new Vector2(pos.X + 12, pos.Y + h + 10);
    }

    private static void Frame(Vector2 pos, Vector2 size)
    {
        var c = T.Accent;
        const float l = 10f, t = 2f;
        var tl = pos + new Vector2(1, 1);
        var br = pos + size - new Vector2(2, 2);
        ChaosGate.Draw.Line(new Vector2(tl.X, br.Y), new Vector2(tl.X + l, br.Y), c, t);
        ChaosGate.Draw.Line(new Vector2(tl.X, br.Y), new Vector2(tl.X, br.Y - l), c, t);
        ChaosGate.Draw.Line(br, br - new Vector2(l, 0), c, t);
        ChaosGate.Draw.Line(br, br - new Vector2(0, l), c, t);
    }

    private static void DrawNav()
    {
        Ui.Spacing();
        foreach (var (page, label) in Nav)
        {
            if (page == Page.Settings)
            {
                Ui.Spacing();
                Ui.Separator();
                Ui.Spacing();
            }
            var count = page switch
            {
                Page.Installed => PluginManager.Entries.Values.Count(e => e.Installed != null),
                Page.All => PluginManager.Entries.Count,
                Page.Updates => PluginManager.Entries.Values.Count(e => e.UpdateAvailable),
                _ => -1,
            };
            var selected = _page == page;
            Ui.PushFont(Font.Display, 15f);
            if (Ui.Selectable($"      {label}##nav{page}", selected, SelectableFlags.None, new Vector2(0, 26)))
                _page = page;
            Ui.PopFont();
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            var mid = new Vector2(min.X + 12, (min.Y + max.Y) / 2);
            if (selected)
            {
                ChaosGate.Draw.RectFilled(min, new Vector2(min.X + 3, max.Y), T.Accent);
                ChaosGate.Draw.Hexagon(mid, 5f, T.Accent);
            }
            else
            {
                ChaosGate.Draw.Hexagon(mid, 3.5f, Theme.WithAlpha(T.TextDim, 0.6f));
            }
            if (count > 0)
            {
                var text = count.ToString();
                var w = Ui.CalcTextSize(text).X;
                var color = page == Page.Updates ? T.Warn : T.TextDim;
                ChaosGate.Draw.Text(new Vector2(max.X - w - 8, min.Y + 4), color, text, Font.Mono);
            }
        }

        var avail = Ui.ContentRegionAvail;
        if (avail.Y > 60)
            Ui.Dummy(new Vector2(0, avail.Y - 52));
        Ui.Separator();
        Ui.PushFont(Font.Mono, 13f);
        Ui.TextColored(T.Accent, "// " + T.Name.ToUpperInvariant());
        Ui.TextDisabled($"open/close: {Keys.Name(Native.Api->ToggleKey())}");
        Ui.PopFont();
    }

    private static void PageHeader(string title, string subtitle)
    {
        Ui.PushFont(Font.Display, 22f);
        Ui.Text(title);
        Ui.PopFont();
        if (subtitle.Length > 0)
            Ui.TextDisabled(subtitle);
        var p = Ui.CursorScreenPos;
        var w = Ui.ContentRegionAvail.X;
        ChaosGate.Draw.Gradient(p, p + new Vector2(w, 1.5f), T.Accent, Theme.WithAlpha(T.Accent, 0f), Theme.WithAlpha(T.Accent, 0f), T.Accent);
        Ui.Dummy(new Vector2(0, 6));
    }

    private static void DrawList()
    {
        var (title, sub) = _page switch
        {
            Page.Installed => ("Installed plugins", "Plugins on this computer. Changes apply at once, without restarting the game."),
            Page.Updates => ("Updates", "Newer versions from the plugin sources. They install live."),
            _ => ("All plugins", "Everything ChaosGate can install from the plugin sources."),
        };
        PageHeader(title, sub);
        if (_page != Page.Installed)
            RemoteBar();

        var tags = PluginManager.Entries.Values.SelectMany(e => e.Display.Tags).Distinct(StringComparer.OrdinalIgnoreCase)
            .OrderBy(x => x, StringComparer.OrdinalIgnoreCase).ToList();
        tags.Insert(0, "All tags");
        if (_tag >= tags.Count)
            _tag = 0;

        Ui.SetNextItemWidth(Math.Max(160, Ui.ContentRegionAvail.X - 300));
        Ui.InputTextWithHint("##search", "Search name, description or tag", ref _search, 64);
        Ui.SameLine();
        Ui.SetNextItemWidth(130);
        var sort = Math.Max(0, Array.IndexOf(SortModes, S.Sort));
        if (Ui.Combo("##sort", ref sort, SortModes))
        {
            S.Sort = SortModes[sort];
            S.Save();
        }
        Ui.SameLine();
        Ui.SetNextItemWidth(150);
        Ui.Combo("##tag", ref _tag, tags);

        if (_page == Page.Updates && PluginManager.Entries.Values.Any(e => e.UpdateAvailable))
        {
            if (Ui.Button("Update all"))
                foreach (var e in PluginManager.Entries.Values.Where(e => e.UpdateAvailable && PluginManager.MayInstallUnasked(e)).ToList())
                    PluginManager.InstallOffer(e, false);
        }
        Ui.Spacing();

        IEnumerable<PluginEntry> q = PluginManager.Entries.Values;
        q = _page switch
        {
            Page.Installed => q.Where(e => e.Installed != null),
            Page.Updates => q.Where(e => e.UpdateAvailable),
            _ => q,
        };
        if (_search.Length > 0)
            q = q.Where(e => e.Display.Name.Contains(_search, StringComparison.OrdinalIgnoreCase)
                             || e.Display.Description.Contains(_search, StringComparison.OrdinalIgnoreCase)
                             || e.Display.Tags.Any(t => t.Contains(_search, StringComparison.OrdinalIgnoreCase)));
        if (_tag > 0)
            q = q.Where(e => e.Display.Tags.Contains(tags[_tag], StringComparer.OrdinalIgnoreCase));
        q = S.Sort switch
        {
            "Status" => q.OrderBy(StatusRank).ThenBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
            "Author" => q.OrderBy(e => e.Display.Author, StringComparer.OrdinalIgnoreCase).ThenBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
            _ => q.OrderBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
        };
        var list = q.ToList();

        Ui.BeginChild("##cards", Vector2.Zero);
        if (list.Count == 0)
        {
            Ui.Spacing();
            Ui.TextDisabled(_page switch
            {
                Page.Installed => "No plugins installed yet. Open ALL PLUGINS to install one.",
                Page.Updates => "Everything is up to date.",
                _ => "No plugins match.",
            });
        }
        foreach (var e in list)
        {
            Ui.PushId(e.InternalName);
            Card(e);
            Ui.PopId();
        }
        Ui.EndChild();
    }

    private static int StatusRank(PluginEntry e) =>
        e.Error != null || PluginManager.HoldOf(e) != null ? 0 : e.UpdateAvailable ? 1 : e.Loaded ? 2 : e.Installed != null ? 3 : 4;

    private static (string Text, Vector4 Color) Status(PluginEntry e) =>
        e.Error != null ? ("ERROR", T.Bad)
        : e.Downloading ? ("DOWNLOADING", T.Accent2)
        : PluginManager.HoldOf(e) is { } hold ? (hold.Badge, hold.Bad ? T.Bad : T.Warn)
        : e.Installed == null && e.Offer == null && e.Newest is { } n && PluginManager.RevokedBy(n) != null ? ("REVOKED", T.Bad)
        : e.UpdateAvailable ? ("UPDATE", T.Warn)
        : e.Loaded ? ("ACTIVE", T.Good)
        : e.Installed != null ? ("OFF", T.TextDim)
        : e.Offer == null && e.Remote is { Verified: false } ? ("REFUSED", T.Bad)
        : ("AVAILABLE", T.Accent);

    private static void Card(PluginEntry e)
    {
        var m = e.Display;
        var (status, statusColor) = Status(e);
        Ui.BeginChild("##card", new Vector2(0, 0), ChildFlags.Borders | ChildFlags.AutoResizeY | ChildFlags.AlwaysUseWindowPadding);
        var cardPos = Ui.WindowPos;

        Ui.PushFont(Font.Body, CardTextSize);
        CardIcon(e);
        Ui.PushFont(Font.Display, CardTitleSize);
        Ui.Text(m.Name);
        Ui.PopFont();
        Ui.SameLine(0, 10);
        Widgets.Badge(status, statusColor);
        Ui.SameLine(0, 6);
        OriginBadge(e);
        TestingBadge(e);
        var meta = $"v{m.Version}  //  {m.Author}";
        Ui.PushFont(Font.Mono, CardMetaSize);
        Ui.SameLine(Math.Max(Ui.WindowSize.X - Ui.CalcTextSize(meta).X - 14, 0));
        Ui.TextDisabled(meta);
        Ui.PopFont();

        if (!S.CompactCards && m.Description.Length > 0)
            Ui.TextWrapped(m.Description);
        if (m.Tags.Length > 0)
        {
            for (var i = 0; i < m.Tags.Length; i++)
            {
                if (i > 0)
                    Ui.SameLine(0, 4);
                Widgets.Chip(m.Tags[i]);
            }
        }
        if (e.Error != null)
            Ui.TextColored(T.Bad, e.Error);
        if (e.InstallError != null)
            Ui.TextColored(T.Bad, e.InstallError);
        if (PluginManager.HoldOf(e) is { } held)
            Ui.TextColored(held.Bad ? T.Bad : T.Warn, held.Text);
        else if (e.Installed != null && !e.InstalledOfficial && !PluginManager.ForThisGame(e.Installed))
            Ui.TextColored(T.Warn, "Made for another game version. Loads because it is a local plugin.");
        if (e.Downloading)
            Ui.TextColored(T.Accent2, "Downloading and checking the signature...");
        else if (e.UpdateAvailable)
            Ui.TextColored(T.Warn, $"Version {e.Offer!.Version} is ready to install" + (e.OfferIsRemote ? " from GitHub." : "."));
        else if (e.UpdateBlocked)
            Ui.TextColored(T.Warn, $"Version {e.Newest!.Version} {PluginManager.NotOffered(e, e.Newest)}.");
        if (e.Remote is { Verified: false } refused)
            Ui.TextColored(T.Bad, $"Version {refused.Entry.Version} from the plugin list was refused: {refused.Problem}.");

        Ui.Spacing();
        if (e.Installed == null && e.Offer == null && e.Newest == null)
        {
        }
        else if (e.Installed == null)
        {
            var accepted = e.Offer != null;
            if (!accepted && e.Error == null && e.Newest is { } newest)
                Ui.TextColored(T.Warn, $"This plugin {PluginManager.NotOffered(e, newest)}.");
            Ui.BeginDisabled(!accepted || e.Downloading);
            if (Ui.Button("Install"))
                PluginManager.InstallOffer(e, true);
            Ui.EndDisabled();
        }
        else
        {
            var enabled = PluginManager.IsEnabled(e);
            if (enabled && !e.Loaded && e.Error != null)
            {
                // Stopped or failed to load while still switched on.
                if (PluginManager.Accepts(e.Installed.ApiLevel))
                {
                    if (Ui.Button("Retry"))
                        PluginManager.Load(e);
                    Ui.SameLine();
                }
                if (Ui.Button("Turn off"))
                    PluginManager.SetEnabled(e, false);
            }
            else if (Ui.ToggleButton("enabled", ref enabled))
            {
                PluginManager.SetEnabled(e, enabled);
            }
            if (e.Loaded && e.Instance!.HasSettings)
            {
                Ui.SameLine();
                if (Ui.Button("Settings"))
                    e.SettingsOpen = !e.SettingsOpen;
            }
            if (e.UpdateAvailable && !e.Downloading)
            {
                Ui.SameLine();
                if (Ui.Button("Update"))
                    PluginManager.InstallOffer(e, false);
            }
            Ui.SameLine();
            if (Ui.Button(_confirmUninstall == e.InternalName ? "Confirm uninstall" : "Uninstall"))
            {
                if (_confirmUninstall == e.InternalName)
                {
                    PluginManager.Uninstall(e);
                    _confirmUninstall = null;
                    Notifications.Add("Uninstalled", m.Name + ". Its settings were kept.");
                }
                else
                {
                    _confirmUninstall = e.InternalName;
                }
            }
            if (e.Loaded)
            {
                var perf = e.DrawMs.ToString("0.00", System.Globalization.CultureInfo.InvariantCulture) + " ms";
                Ui.SameLine(Math.Max(Ui.WindowSize.X - Ui.CalcTextSize(perf).X - 14, 0));
                Ui.TextDisabled(perf);
                if (Ui.IsItemHovered())
                    Ui.SetTooltip("Average time this plugin takes per frame.");
            }
        }

        var expanded = _expanded == e.InternalName;
        if (Ui.SmallButton(expanded ? "Hide details" : "Details"))
            _expanded = expanded ? null : e.InternalName;
        if (expanded)
        {
            Ui.Indent(8);
            if (m.Changelog.Length > 0)
            {
                Ui.TextColored(T.Accent, "Changelog");
                Ui.TextWrapped(m.Changelog);
            }
            if (PluginManager.Accepts(m.ApiLevel) && PluginManager.Since(m.ApiLevel) is { } since)
                Ui.TextDisabled($"Works with ChaosGate {since} or newer.");
            if (m.Clients.Length > 0)
                Ui.TextDisabled("Made for game version " + string.Join(", ", m.Clients.Select(c => c.Length == 64 ? c[..12] + "..." : c)) + ".");
            ReleaseDetails(m);
            Ui.TextDisabled("Source: " + PluginManager.SourceOf(e));
            TestingOptIn(e);
            if ((e.Installed?.Directory ?? m.Directory).Length > 0)
                Ui.TextDisabled("Folder: " + (e.Installed?.Directory ?? m.Directory));
            if (e.Installed != null && Ui.SmallButton("Open folder"))
                OpenFolder(e.Installed.Directory);
            ReportButton(e);
            Ui.Unindent(8);
        }

        Ui.PopFont();
        var cardSize = Ui.WindowSize;
        ChaosGate.Draw.RectFilled(cardPos, cardPos + new Vector2(3, cardSize.Y), statusColor);
        Ui.EndChild();
        Ui.Spacing();
    }

    private static void DrawProfiles()
    {
        Ui.TextDisabled("Named sets of enabled plugins. Applying one switches plugins on and off at once.");
        Ui.Spacing();
        var profiles = PluginManager.State.Profiles;
        Ui.SetNextItemWidth(260);
        Ui.InputTextWithHint("##newprofile", "Profile name", ref _newProfile, 40);
        Ui.SameLine();
        Ui.BeginDisabled(_newProfile.Trim().Length == 0);
        if (Ui.Button("Save current set"))
        {
            profiles[_newProfile.Trim()] = PluginManager.State.Enabled.ToList();
            PluginManager.SaveState();
            Notifications.Add("Profile saved", _newProfile.Trim(), NotifyKind.Success);
            _newProfile = "";
        }
        Ui.EndDisabled();
        Ui.Spacing();
        if (profiles.Count == 0)
            Ui.TextDisabled("No profiles yet. Enable the plugins you want, name the set and save it.");
        foreach (var (name, plugins) in profiles.OrderBy(p => p.Key, StringComparer.OrdinalIgnoreCase).ToList())
        {
            Ui.PushId("profile" + name);
            Ui.BeginChild("##profile", Vector2.Zero, ChildFlags.Borders | ChildFlags.AutoResizeY | ChildFlags.AlwaysUseWindowPadding);
            Ui.PushFont(Font.Display, CardTitleSize);
            Ui.Text(name);
            Ui.PopFont();
            Ui.TextDisabled(plugins.Count == 0 ? "No plugins" : string.Join(", ", plugins));
            if (Ui.Button("Apply"))
            {
                PluginManager.ApplyProfile(plugins);
                Notifications.Add("Profile applied", name, NotifyKind.Success);
            }
            Ui.SameLine();
            if (Ui.Button("Replace with current"))
            {
                profiles[name] = PluginManager.State.Enabled.ToList();
                PluginManager.SaveState();
            }
            Ui.SameLine();
            if (Ui.Button("Delete"))
            {
                profiles.Remove(name);
                PluginManager.SaveState();
            }
            Ui.EndChild();
            Ui.PopId();
            Ui.Spacing();
        }
    }

    private static void DrawAppearance()
    {
        Ui.TextDisabled("Themes apply to ChaosGate and every plugin window.");
        Ui.Spacing();
        var changed = false;
        var avail = Ui.ContentRegionAvail.X;
        var w = 196f;
        var perRow = Math.Max(1, (int)((avail + 8) / (w + 8)));
        for (var i = 0; i < Presets.All.Length; i++)
        {
            var p = Presets.All[i];
            if (i % perRow != 0)
                Ui.SameLine(0, 8);
            var selected = p.Name.Equals(S.Theme, StringComparison.OrdinalIgnoreCase);
            if (Ui.Selectable($"##theme{p.Name}", selected, SelectableFlags.None, new Vector2(w, 78)))
            {
                S.Theme = p.Name;
                S.AccentOverride = null;
                changed = true;
            }
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            ChaosGate.Draw.Gradient(min, max, p.Bg, p.Panel, p.Frame, p.Bg);
            ChaosGate.Draw.RectFilled(min, new Vector2(max.X, min.Y + 3), p.Accent);
            ChaosGate.Draw.Hexagon(min + new Vector2(17, 25), 7f, p.Accent);
            ChaosGate.Draw.Text(min + new Vector2(30, 14), p.Text, p.Name.ToUpperInvariant(), Font.Display, 17f);
            ChaosGate.Draw.Text(min + new Vector2(12, 42), p.TextDim, p.Tagline, Font.Body, 13f);
            ChaosGate.Draw.RectFilled(new Vector2(max.X - 46, max.Y - 14), new Vector2(max.X - 30, max.Y - 6), p.Accent);
            ChaosGate.Draw.RectFilled(new Vector2(max.X - 26, max.Y - 14), new Vector2(max.X - 10, max.Y - 6), p.Accent2);
            if (selected)
                ChaosGate.Draw.Rect(min, max, p.Accent, 0, 2f);
        }

        Ui.Spacing();
        Ui.SeparatorText("Customise");
        var custom = S.AccentOverride != null;
        if (Ui.Checkbox("Custom accent colour", ref custom))
        {
            S.AccentOverride = custom ? new[] { T.Accent.X, T.Accent.Y, T.Accent.Z } : null;
            changed = true;
        }
        if (S.AccentOverride != null)
        {
            Ui.SameLine();
            var c = new Vector4(S.AccentOverride[0], S.AccentOverride[1], S.AccentOverride[2], 1f);
            Ui.SetNextItemWidth(220);
            if (Ui.ColorEdit("##accent", ref c))
            {
                S.AccentOverride = new[] { c.X, c.Y, c.Z };
                changed = true;
            }
        }

        var opacity = (int)MathF.Round(S.Opacity * 100);
        Ui.SetNextItemWidth(260);
        if (Ui.SliderInt("Window opacity", ref opacity, 40, 100, "%d%%")) { S.Opacity = opacity / 100f; changed = true; }
        var scale = (int)MathF.Round(S.UiScale * 100);
        Ui.SetNextItemWidth(260);
        if (Ui.SliderInt("Text and UI size", ref scale, 75, 200, "%d%%")) { S.UiScale = scale / 100f; changed = true; }
        var pluginText = (int)MathF.Round(S.PluginTextSize);
        Ui.SetNextItemWidth(260);
        if (Ui.SliderInt("Plugin settings text", ref pluginText, 12, 20, "%d px")) { S.PluginTextSize = pluginText; changed = true; }
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Text size in plugin settings windows, before the UI size above.");
        var deco = S.Decorations;
        if (Ui.Checkbox("Header line art and frame corners", ref deco)) { S.Decorations = deco; changed = true; }
        var compact = S.CompactCards;
        if (Ui.Checkbox("Compact plugin cards (hide descriptions)", ref compact)) { S.CompactCards = compact; changed = true; }
        Ui.Spacing();
        if (Ui.Button("Reset appearance"))
        {
            var fresh = new FrameworkSettings { Notifications = S.Notifications, Sort = S.Sort };
            Style.Settings = fresh;
            changed = true;
        }
        if (changed)
        {
            _saveAt = Environment.TickCount64 + 600;
            Style.Invalidate();
        }
    }

    private static void DrawSettings()
    {
        PageHeader("Settings", "");
        DrawTabs();
        Ui.BeginChild("##settings-body", Vector2.Zero);
        switch (_tab)
        {
            case SettingsTab.General:
                DrawGeneral();
                break;
            case SettingsTab.Appearance:
                DrawAppearance();
                break;
            case SettingsTab.Profiles:
                DrawProfiles();
                break;
        }
        Ui.EndChild();
    }

    private static void DrawTabs()
    {
        var start = Ui.CursorScreenPos;
        var right = start.X + Ui.ContentRegionAvail.X;
        for (var i = 0; i < Tabs.Length; i++)
        {
            var (tab, label) = Tabs[i];
            if (i > 0)
                Ui.SameLine(0, 4);
            Ui.PushFont(Font.Display, 15f);
            var w = Ui.CalcTextSize(label).X + 28;
            var selected = _tab == tab;
            if (Ui.Selectable($"{label}##tab{tab}", selected, SelectableFlags.None, new Vector2(w, 24)))
                _tab = tab;
            Ui.PopFont();
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            if (selected)
                ChaosGate.Draw.RectFilled(new Vector2(min.X, max.Y - 2), max, T.Accent);
            if (tab == SettingsTab.Profiles && PluginManager.State.Profiles.Count > 0)
                ChaosGate.Draw.Text(new Vector2(max.X - 12, min.Y + 2), T.TextDim, PluginManager.State.Profiles.Count.ToString(), Font.Mono, 11f);
        }
        var y = Ui.ItemRectMax.Y;
        ChaosGate.Draw.Line(new Vector2(start.X, y), new Vector2(right, y), T.Border, 1f);
        Ui.Dummy(new Vector2(0, 6));
    }

    private static void DrawGeneral()
    {
        var state = PluginManager.State;

        Ui.SeparatorText("Controls");
        Ui.AlignTextToFramePadding();
        Ui.Text("Open and close ChaosGate:");
        Ui.SameLine();
        Ui.TextColored(T.Accent, Keys.Name(Native.Api->ToggleKey()));
        Ui.SameLine();
        if (CapturingKey)
        {
            Ui.TextColored(T.Warn, "Press a key now (Esc cancels)");
        }
        else if (Ui.Button("Change"))
        {
            CapturingKey = true;
        }

        DrawSources();

        Ui.SeparatorText("Plugins");
        var autoUpdate = state.AutoUpdate;
        if (Ui.Checkbox("Install updates from the local folder automatically", ref autoUpdate))
        {
            state.AutoUpdate = autoUpdate;
            PluginManager.SaveState();
        }
        var hotReload = state.HotReload;
        if (Ui.Checkbox("Reload a plugin when its files change", ref hotReload))
        {
            state.HotReload = hotReload;
            PluginManager.SaveState();
        }
        var notify = S.Notifications;
        if (Ui.Checkbox("Show notifications in the corner", ref notify))
        {
            S.Notifications = notify;
            S.Save();
        }
        if (Ui.Button("Reload all plugins"))
        {
            foreach (var e in PluginManager.Entries.Values.Where(x => x.Loaded).ToList())
            {
                PluginManager.Unload(e);
                PluginManager.Load(e);
            }
            Notifications.Add("Plugins reloaded", $"{PluginManager.Active.Length} active");
        }
        Ui.SameLine();
        if (Ui.Button("Open plugin folder"))
            OpenFolder(PluginManager.InstalledRoot);
        Ui.SameLine();
        if (Ui.Button("Open ChaosGate data"))
            OpenFolder(Host.HomeDir);

        Ui.SeparatorText("Troubleshooting");
        var diag = Native.Api->DiagnosticsOpen() != 0;
        if (Ui.Checkbox("Show the diagnostics window", ref diag))
            Native.Api->SetDiagnosticsOpen(diag ? (byte)1 : (byte)0);
        if (Ui.Button("Test notification"))
            Notifications.Add("Hello from the Chaos Gate", "Notifications look like this.");
    }

    private static void DrawAbout()
    {
        PageHeader("About", "");
        Ui.PushFont(Font.Mono, 14f);
        Ui.Text($"ChaosGate framework  {Host.Version}");
        Ui.Text($".NET                 {Environment.Version}");
        Ui.Text($"Client               {Native.ClientVersion()}");
        Ui.Text($"Data folder          {Host.HomeDir}");
        Ui.Text($"Official plugins     {(PluginManager.RemoteActive ? PluginManager.State.RemoteUrl : "off")}");
        Ui.Text($"Local plugins        {(PluginManager.State.LocalSource ? PluginManager.AvailableRoot : "off")}");
        Ui.PopFont();
        Ui.Spacing();
        Ui.SeparatorText("Ground rules");
        Ui.TextWrapped("ChaosGate plugins never change game files. Following the server's wishes, they add no automation, " +
                       "reveal nothing the game keeps hidden, and replace nothing players earn or buy.");
        Ui.Spacing();
        Ui.TextDisabled("A fan-made tool for the Re-Fragmented community. Not affiliated with the game's rights holders.");
        Ui.Spacing();
        if (Ui.Button("Report a problem"))
            PluginManager.OpenIssues();
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Opens the ChaosGate issues page on GitHub in your browser.");
    }

    public static void OpenFolder(string path)
    {
        try
        {
            Directory.CreateDirectory(path);
            Process.Start(new ProcessStartInfo("explorer.exe", "\"" + path + "\"") { UseShellExecute = false })?.Dispose();
        }
        catch (Exception ex)
        {
            Host.Log("could not open folder: " + ex.Message);
        }
    }
}

internal static class Widgets
{
    public static void Badge(string text, Vector4 color)
    {
        Ui.PushFont(Font.Mono, 12f);
        var size = Ui.CalcTextSize(text) + new Vector2(12, 4);
        var p = Ui.CursorScreenPos + new Vector2(0, 3);
        Draw.RectFilled(p, p + size, Theme.WithAlpha(color, 0.16f));
        Draw.Rect(p, p + size, Theme.WithAlpha(color, 0.85f));
        Draw.Text(p + new Vector2(6, 2), color, text, Font.Mono, 12f);
        Ui.Dummy(size + new Vector2(0, 3));
        Ui.PopFont();
    }

    public static void Chip(string text)
    {
        Ui.PushFont(Font.Mono, 12f);
        var size = Ui.CalcTextSize(text) + new Vector2(10, 4);
        var p = Ui.CursorScreenPos;
        var t = Theme.Current;
        Draw.RectFilled(p, p + size, Theme.WithAlpha(t.Accent2, 0.10f));
        Draw.Text(p + new Vector2(5, 2), Theme.Mix(t.Accent2, t.Text, 0.7f), text, Font.Mono, 12f);
        Ui.Dummy(size);
        Ui.PopFont();
    }
}

internal static partial class Keys
{
    [LibraryImport("user32.dll")]
    private static partial uint MapVirtualKeyW(uint code, uint mapType);

    [LibraryImport("user32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial int GetKeyNameTextW(int lParam, [Out] char[] buffer, int size);

    private static readonly HashSet<uint> Extended = new() { 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x2D, 0x2E, 0x6F, 0x90 };

    public static string Name(uint vk)
    {
        var scan = MapVirtualKeyW(vk, 0);
        var lParam = (int)((scan & 0xFF) << 16) | (Extended.Contains(vk) ? 1 << 24 : 0);
        var buf = new char[64];
        var n = GetKeyNameTextW(lParam, buf, buf.Length);
        return n > 0 ? new string(buf, 0, n) : $"Key 0x{vk:X2}";
    }
}
