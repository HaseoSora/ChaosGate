using System.Diagnostics;
using System.Numerics;
using System.Runtime.InteropServices;

namespace ChaosGate;

internal static unsafe partial class Installer
{
    private enum Page { Installed, All, Updates, Settings, About }
    private enum SettingsTab { General, Plugins, Appearance, Profiles }

    private static readonly (Page Page, string Label)[] Nav =
    {
        (Page.Installed, "INSTALLED"), (Page.All, "ALL PLUGINS"), (Page.Updates, "UPDATES"),
        (Page.Settings, "SETTINGS"), (Page.About, "ABOUT"),
    };

    private static readonly (SettingsTab Tab, string Label)[] Tabs =
    {
        (SettingsTab.General, "GENERAL"), (SettingsTab.Plugins, "PLUGINS"), (SettingsTab.Appearance, "APPEARANCE"), (SettingsTab.Profiles, "PROFILES"),
    };

    // Menu options are larger than body text (15, cards 14); headers are double struck.
    private const float NavTextSize = 16f, TabTextSize = 16f, ContentTextSize = 15f;
    private const float CardTitleSize = 16f, CardTextSize = 14f, CardMetaSize = 12f;

    // Stored names; the combo shows the matching label.
    private static readonly string[] SortModes = { "Name", "Status", "Author", "Updated" };
    private static readonly string[] SortLabels = { "By name", "By status", "By author", "Recently updated" };
    private static readonly string[] SortModesNoAuthor = { "Name", "Status", "Updated" };
    private static readonly string[] SortLabelsNoAuthor = { "By name", "By status", "Recently updated" };
    private const float SortWidth = 150;
    private const InputTextFlags EscapeClearsAll = (InputTextFlags)(1 << 7);

    private static Page _page = Page.Installed;
    private static SettingsTab _tab = SettingsTab.General;
#if CHAOSGATE_TEST
    private static readonly (Page, SettingsTab)[] TestPages =
    {
        (Page.Installed, SettingsTab.General), (Page.Settings, SettingsTab.Appearance), (Page.Settings, SettingsTab.General),
        (Page.Settings, SettingsTab.Profiles), (Page.About, SettingsTab.General), (Page.All, SettingsTab.General),
        (Page.Settings, SettingsTab.Plugins), (Page.Updates, SettingsTab.General),
    };
#endif
    private static string _search = "";
    private static string? _expanded;
    private static int _tag;
    private static string _newProfile = "";
    private static string? _confirmUninstall;
    private static bool _deleteSettings;
    private static string? _confirmSave, _confirmDelete, _confirmApply, _confirmReplace, _renaming;
    private static List<string> _unsaved = new();
    private static bool _losesColours;
    private static string _renameText = "";
    private static bool _updateAllClicked;
    private static int? _pendingScale;
    private static string _caption = "";
    private static float _captionWidth;
    private static bool _minimized, _placeBar;
    private static Vector2 _barPos;
#if CHAOSGATE_TEST
    private static bool _testMinimized;
#endif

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
        RecheckDeletedSettings();
        var fade = MenuFade.Alpha;
        if (fade < 1f)
            Ui.PushStyleVar(StyleVar.Alpha, fade);
        ChaosGate.Draw.Fade = fade;
        if (_minimized)
            DrawBar();
        else
            DrawWindow();
        ChaosGate.Draw.Fade = 1f;
        if (fade < 1f)
            Ui.PopStyleVar();
    }

    // The menu closing ends a minimize, so the toggle key brings the whole window back.
    internal static void MenuClosed()
    {
        CapturingKey = false;
        _minimized = false;
        ZoomMenuClosed();
    }

    private static void DrawWindow()
    {
        PushZoom(ZoomBeforeBegin());
        var open = true;
        // ImGui's rectangular background, border and resting resize grip give way to the drawn plate.
        // Only safe because this window has no scrollbar: ImGui draws one inside Begin, under the plate.
        Ui.PushStyleColor(StyleColor.WindowBg, Clear);
        Ui.PushStyleColor(BorderColor, Clear);
        Ui.PushStyleColor(ResizeGripColor, Clear);
        var shown = Ui.BeginOwn("ChaosGate###chaosgate-installer", ref open, WindowFlags.NoTitleBar | WindowFlags.NoCollapse | WindowFlags.NoScrollbar);
        Ui.PopStyleColor(3);
        if (shown)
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
            // Style sizes pushed before Begin must stay balanced inside the window; only fonts and drawn sizes follow a late change.
            Ui.Zoom = ZoomAfterBegin(winPos, winSize);
            // Text drawn without a pushed font uses the default one, which only zooms when pushed at the zoomed size.
            var baseFont = Ui.Zoom != 1f;
            if (baseFont)
                Ui.PushFont(Font.Body, Ui.CalcTextSize("").Y / Style.Scale);
            Plate(winPos, winSize);
            Header(winPos, winSize, ref open);
#if CHAOSGATE_TEST
            if (!_testMinimized && Environment.GetEnvironmentVariable("CHAOSGATE_TEST_MINIMIZED") == "1")
            {
                _testMinimized = true;
                Minimize(winPos);
            }
#endif

            Ui.BeginChild("##nav", new Vector2(190 * Ui.Scale, 0), ChildFlags.Borders);
            DrawNav();
            Ui.EndChild();
            Ui.SameLine();
            // Content sits straight on the window background, the strongest contrast; the nav keeps its panel tint.
            Ui.PushStyleColor(StyleColor.ChildBg, Clear);
            Ui.BeginChild("##content", Vector2.Zero, ChildFlags.None);
            Ui.PopStyleColor();
            Ui.PushFont(Font.Body, ContentTextSize);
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
            Ui.PopFont();
            Ui.EndChild();

            if (S.Decorations)
                Ornaments(winPos, winSize);
            if (baseFont)
                Ui.PopFont();
        }
        Ui.End();
        PopZoom();
        if (!open)
            Native.Api->SetMenuOpen(0);
    }

    // Minimized, the caption strip is a window of its own, so the main window keeps its size, position and saved settings.
    private static void DrawBar()
    {
        PushZoom(_zoomOn ? _zoom : 1f);
        var k = Ui.Scale;
        var strip = StripHeight * k;
        var width = MathF.Ceiling(StripCut(k) + 6 * k + (_captionWidth > 0 ? _captionWidth : 200 * k) + 18 * k + 2 * CaptionButton * k);
        if (_placeBar)
        {
            _placeBar = false;
            // The bar is pinned to the game viewport; a manager dragged outside the game window would leave it off-screen.
            Ui.SetNextWindowPos(Vector2.Clamp(_barPos, Vector2.Zero, Vector2.Max(Vector2.Zero, Ui.DisplaySize - new Vector2(width, strip))), Cond.Always);
        }
        Ui.SetNextWindowSize(new Vector2(width, strip), Cond.Always);
        var open = true;
        Ui.PushStyleColor(StyleColor.WindowBg, Clear);
        Ui.PushStyleColor(BorderColor, Clear);
        Ui.PushStyleVar(WindowMinSize, Vector2.One);
        var shown = Ui.BeginOwn("ChaosGate###chaosgate-installer-bar", ref open,
            WindowFlags.NoTitleBar | WindowFlags.NoCollapse | WindowFlags.NoScrollbar | WindowFlags.NoResize | WindowFlags.NoSavedSettings);
        Ui.PopStyleVar();
        Ui.PopStyleColor(2);
        if (shown)
        {
            var pos = Ui.WindowPos;
            var size = Ui.WindowSize;
            if (CaptionStrip(pos, pos.X + size.X, StripCut(k), ref open))
                _minimized = false;
            Shape.Outline(pos, pos + size, StripCut(k), Shape.Cut.TopLeft, Theme.WithAlpha(T.Border, 0.85f), 1f, Shape.WindowInset);
        }
        Ui.End();
        PopZoom();
        if (!open)
            Native.Api->SetMenuOpen(0);
    }

    private static void Minimize(Vector2 windowPos)
    {
        _minimized = true;
        _placeBar = true;
        _barPos = windowPos;
        CapturingKey = false;
    }

    // Right-aligned on the current line, or straight after the last item when that would overlap it.
    private static void SameLineRight(float width)
    {
        Ui.SameLine();
        var cursor = Ui.CursorScreenPos.X - Ui.WindowPos.X;
        var x = Ui.WindowSize.X - width - 14f * Ui.Scale;
        if (x > cursor)
            Ui.SameLine(x);
    }

    private const float WindowCut = 12f;
    private static readonly Vector4 Clear = new(0, 0, 0, 0);
    private const StyleColor BorderColor = (StyleColor)5, ResizeGripColor = (StyleColor)31;
    private const Shape.Cut WindowCuts = Shape.Cut.TopLeft | Shape.Cut.BottomRight;

    private static void Plate(Vector2 pos, Vector2 size)
    {
        var cut = WindowCut * Ui.Scale;
        Shape.Fill(pos, pos + size, cut, WindowCuts, Theme.WithAlpha(T.Bg, Math.Clamp(S.Opacity, 0.4f, 1f)));
        Shape.Outline(pos, pos + size, cut, WindowCuts, Theme.WithAlpha(T.Border, 0.85f), 1f, Shape.WindowInset);
    }

    private const float StripHeight = 20f, CaptionButton = 32f;
    private const StyleVar WindowMinSize = (StyleVar)5;

    // The bar is only a strip high; Shape clamps a chamfer to half of that.
    private static float StripCut(float k) => MathF.Min(WindowCut * k, (StripHeight * k - 2 * Shape.WindowInset) * 0.5f);

    private static void Header(Vector2 pos, Vector2 size, ref bool open)
    {
        var k = Ui.Scale;
        var strip = StripHeight * k;
        var h = strip + 44f * k;
        var right = pos.X + size.X;

        if (CaptionStrip(pos, right, WindowCut * k, ref open))
            Minimize(pos);
        ChaosGate.Draw.Line(new Vector2(pos.X, pos.Y + strip), new Vector2(right, pos.Y + strip), Theme.WithAlpha(T.Border, 0.85f), 1f);

        Brand.Emblem(pos + new Vector2(28 * k, strip + 22 * k), 34f * k, Environment.TickCount64 / 1000.0, T);
        BoldText(pos + new Vector2(52 * k, strip + 6 * k), T.Text, "ChaosGate", Font.Display, 26f * k);

        ChaosGate.Draw.Line(new Vector2(pos.X, pos.Y + h), new Vector2(right, pos.Y + h), Theme.WithAlpha(T.Border, 0.85f), 1f);
        Ui.CursorScreenPos = new Vector2(pos.X + 12 * k, pos.Y + h + 10 * k);
    }

    // Title strip, like the ALTIMIT desktop's app windows; its left end follows the window's chamfer. Returns true when
    // the minimize button (restore on the bar) was clicked.
    private static bool CaptionStrip(Vector2 pos, float right, float cut, ref bool open)
    {
        var k = Ui.Scale;
        var strip = StripHeight * k;
        var left = Theme.Mix(T.Accent, T.Bg, 0.42f);
        var faint = Theme.Mix(T.Accent, T.Bg, 0.08f);
        Span<Vector2> head = stackalloc Vector2[4];
        head[0] = new Vector2(pos.X, pos.Y + cut);
        head[1] = new Vector2(pos.X + cut, pos.Y);
        head[2] = new Vector2(pos.X + cut, pos.Y + strip);
        head[3] = new Vector2(pos.X, pos.Y + strip);
        ChaosGate.Draw.Polygon(head, left);
        ChaosGate.Draw.Gradient(new Vector2(pos.X + cut, pos.Y), new Vector2(right, pos.Y + strip), left, faint, faint, left);
        if (_caption.Length == 0)
            _caption = "CHAOSGATE  //  " + Host.Version;
        _captionWidth = ChaosGate.Draw.TextSpaced(pos + new Vector2(cut + 6 * k, 3 * k), Theme.Mix(T.Accent2, T.Bg, 0.6f), _caption, 1.5f * k, Font.Mono, 12f);

        // Caption buttons drawn like the launcher's: thin glyphs, red fill on close hover.
        var minMin = new Vector2(right - 2 * CaptionButton * k, pos.Y);
        var minMax = new Vector2(right - CaptionButton * k, pos.Y + strip);
        var minimize = CaptionButtonAt("##minimize", minMin, minMax, Theme.Mix(T.Text, faint, 0.1f));
        var c = Snap((minMin + minMax) * 0.5f);
        var g = MathF.Round(4.5f * k);
        if (_minimized)
            ChaosGate.Draw.Rect(c - new Vector2(g, g), c + new Vector2(g + 1, g + 1), T.Text);
        else
            ChaosGate.Draw.Line(c + new Vector2(-g, 1.5f), c + new Vector2(g + 1, 1.5f), T.Text, 1f);

        var closeMin = new Vector2(right - CaptionButton * k, pos.Y);
        var closeMax = new Vector2(right, pos.Y + strip);
        if (CaptionButtonAt("##close", closeMin, closeMax, Theme.Mix(T.Bad, T.Bg, 0.45f)))
            open = false;
        c = (closeMin + closeMax) * 0.5f;
        g = 4.5f * k;
        ChaosGate.Draw.Line(c + new Vector2(-g, -g), c + new Vector2(g, g), T.Text, 1.2f);
        ChaosGate.Draw.Line(c + new Vector2(-g, g), c + new Vector2(g, -g), T.Text, 1.2f);
        return minimize;
    }

    private static Vector2 Snap(Vector2 v) => new(MathF.Floor(v.X), MathF.Floor(v.Y));

    private static bool CaptionButtonAt(string id, Vector2 min, Vector2 max, Vector4 hoverFill)
    {
        Ui.CursorScreenPos = min;
        Ui.PushStyleColor(StyleColor.Button, Clear);
        Ui.PushStyleColor(StyleColor.ButtonHovered, Clear);
        Ui.PushStyleColor(StyleColor.ButtonActive, Clear);
        var clicked = Ui.PlainButton(id, max - min);
        var hovered = Ui.IsItemHovered();
        Ui.PopStyleColor(3);
        if (hovered)
            ChaosGate.Draw.RectFilled(min + new Vector2(0, 1), max - new Vector2(1, 0), hoverFill);
        return clicked;
    }

    // Bahnschrift is loaded in one weight; headers get a 1 px double strike instead.
    private static void BoldText(Vector2 pos, Vector4 color, string text, Font font, float size)
    {
        ChaosGate.Draw.Text(pos, color, text, font, size);
        ChaosGate.Draw.Text(pos + new Vector2(MathF.Max(1f, MathF.Round(size / 26f)), 0), color, text, font, size);
    }

    private static void Heading(string text)
    {
        Ui.PushFont(Font.Display, CardTitleSize);
        Ui.Text(text);
        ChaosGate.Draw.Text(Ui.ItemRectMin + new Vector2(1, 0), T.Text, text, Font.Display);
        Ui.PopFont();
    }

    // Triangle pair right of the header; "//" along the bottom-right chamfer.
    private static Vector4 OrnamentColor => Theme.WithAlpha(Theme.Mix(T.TextDim, T.Bg, 0.6f), 0.9f);

    private static void Ornaments(Vector2 pos, Vector2 size)
    {
        var k = Ui.Scale;
        var strip = 20f * k;
        var side = 12f * k;
        var x = pos.X + size.X - 72f * k;
        if (x > pos.X + 260f * k)
            Shape.TrianglePair(new Vector2(x, pos.Y + strip + 22f * k - side * 0.95f), side, OrnamentColor);
        Shape.DoubleSlash(pos + size, WindowCut * k, 4f * k, 9f * k, MathF.Max(1.5f, 2f * k), OrnamentColor);
    }

    // Passive bar: dimmed accent on every entry; active bar: full accent on the selected one.
    private static Vector4 PassiveBar => Theme.Mix(T.Accent, T.Panel, 0.35f);
    private static Vector4 MenuText(bool selected, bool hovered) =>
        selected ? T.Text : hovered ? Theme.Mix(T.Text, T.TextDim, 0.6f) : T.TextDim;

    private static bool MouseIn(Vector2 min, Vector2 max)
    {
        var m = Ui.MousePos;
        return Ui.IsWindowHovered() && m.X >= min.X && m.X < max.X && m.Y >= min.Y && m.Y < max.Y;
    }

    private static void DrawNav()
    {
        var k = Ui.Scale;
        var rowH = 28f * k;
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
                Page.Installed => Cache.Installed,
                Page.All => Cache.All,
                Page.Updates => Cache.Updates,
                _ => -1,
            };
            var selected = _page == page;
            // The highlight is drawn before the item so it sits under the label.
            var at = Ui.CursorScreenPos;
            var end = at + new Vector2(Ui.ContentRegionAvail.X, rowH);
            var hovered = !selected && MouseIn(at, end);
            if (selected)
                Shape.Fill(at, end, 8f * k, Shape.Cut.BottomRight, Theme.Mix(T.Accent, T.Panel, 0.2f));
            else if (hovered)
                ChaosGate.Draw.RectFilled(at, end, Theme.WithAlpha(T.Text, 0.06f));
            Ui.PushStyleColor(StyleColor.Header, Clear);
            Ui.PushStyleColor(StyleColor.HeaderHovered, Clear);
            Ui.PushStyleColor(StyleColor.HeaderActive, Theme.WithAlpha(T.Accent, 0.25f));
            Ui.PushStyleColor(StyleColor.Text, MenuText(selected, hovered));
            Ui.PushFont(Font.Display, NavTextSize);
            if (Ui.Selectable($"      {label}##nav{page}", selected, SelectableFlags.None, new Vector2(0, rowH)))
            {
                _page = page;
                CapturingKey = false;
                _confirmUninstall = null;
                _updateAllClicked = false;
            }
            Ui.PopFont();
            Ui.PopStyleColor(4);
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            var mid = new Vector2(min.X + 12 * k, (min.Y + max.Y) / 2);
            ChaosGate.Draw.RectFilled(min, new Vector2(min.X + (selected ? 3f : 2f) * k, max.Y), selected ? T.Accent : PassiveBar);
            if (selected)
                ChaosGate.Draw.Hexagon(mid, 5f * k, T.Accent);
            else
                ChaosGate.Draw.Hexagon(mid, 3.5f * k, Theme.WithAlpha(T.TextDim, hovered ? 0.9f : 0.6f));
            if (count > 0)
            {
                var text = CountText(count);
                var w = Ui.CalcTextSize(text).X;
                var color = page == Page.Updates ? T.Warn : T.TextDim;
                ChaosGate.Draw.Text(new Vector2(max.X - w - 8 * k, (min.Y + max.Y - Ui.CalcTextSize(text).Y) * 0.5f), color, text, Font.Mono);
            }
        }

        Ui.PushFont(Font.Mono, 13f);
        var hint = ToggleHint();
        // One text line plus item spacing and the window's bottom padding.
        var reserve = Ui.CalcTextSize(hint).Y + 20f * Z;
        var avail = Ui.ContentRegionAvail;
        if (avail.Y > reserve)
            Ui.Dummy(new Vector2(0, avail.Y - reserve));
        Ui.TextColored(Theme.WithAlpha(T.TextDim, 0.7f), hint);
        Ui.PopFont();
    }

    private sealed class ListStats
    {
        public int Installed, All, Updates, SkippedTesting, Authors;
        public string[] Tags = { "All tags" };
    }

    private static ListStats _stats = new();
    private static (int Scan, int Count, long Second) _statsKey = (-1, -1, -1);

    // Holds and revocations can change an entry without a rescan, so the counts also refresh once a second.
    private static ListStats Cache
    {
        get
        {
            var key = (PluginManager.ScanCount, PluginManager.Entries.Count, Environment.TickCount64 / 1000);
            if (key == _statsKey)
                return _stats;
            _statsKey = key;
            var entries = PluginManager.Entries.Values;
            var tags = entries.SelectMany(e => e.Display.Tags).Distinct(StringComparer.OrdinalIgnoreCase)
                .OrderBy(x => x, StringComparer.OrdinalIgnoreCase).Prepend("All tags").ToArray();
            var fresh = new ListStats
            {
                Installed = entries.Count(e => e.Installed != null),
                All = PluginManager.Entries.Count,
                Updates = entries.Count(e => e.UpdateAvailable || e.Content != null),
                SkippedTesting = entries.Count(e => e.UpdateAvailable && !PluginManager.MayInstallUnasked(e)),
                Authors = entries.Select(e => e.Display.Author).Distinct(StringComparer.OrdinalIgnoreCase).Count(),
                Tags = _stats.Tags.SequenceEqual(tags, StringComparer.Ordinal) ? _stats.Tags : tags,
            };
            _stats = fresh;
            return fresh;
        }
    }

    private static readonly Dictionary<int, string> CountTexts = new();

    private static string CountText(int n)
    {
        if (!CountTexts.TryGetValue(n, out var s))
            CountTexts[n] = s = n.ToString();
        return s;
    }

    private static uint _hintKey = uint.MaxValue;
    private static string _hint = "", _keyName = "";

    private static string ToggleKeyName()
    {
        var vk = Native.Api->ToggleKey();
        if (vk != _hintKey)
        {
            _hintKey = vk;
            _keyName = Keys.Name(vk);
            _hint = "Menu key: " + _keyName;
        }
        return _keyName;
    }

    private static string ToggleHint()
    {
        ToggleKeyName();
        return _hint;
    }

    private static void DrawList()
    {
        if (_page == Page.Updates)
            RemoteBar();

        var c = Cache;
        var tags = c.Tags;
        var showTags = tags.Length > 2;
        if (_tag >= tags.Length || !showTags)
            _tag = 0;
        var (sortModes, sortLabels) = c.Authors > 1 ? (SortModes, SortLabels) : (SortModesNoAuthor, SortLabelsNoAuthor);

        var reserve = (SortWidth + (showTags ? 150 : 0) + 20) * Ui.Scale;
        Ui.SetNextItemWidth(Math.Max(160 * Z, Ui.ContentRegionAvail.X - reserve));
        Ui.InputTextWithHint("##search", "Search", ref _search, 64, EscapeClearsAll);
        Ui.SameLine();
        Ui.SetNextItemWidth(SortWidth * Ui.Scale);
        var sort = Array.IndexOf(sortModes, S.Sort);
        if (sort < 0)
            sort = 0;
        if (Ui.Combo("##sort", ref sort, sortLabels))
        {
            S.Sort = sortModes[sort];
            S.Save();
        }
        if (showTags)
        {
            Ui.SameLine();
            Ui.SetNextItemWidth(150 * Ui.Scale);
            Ui.Combo("##tag", ref _tag, tags);
        }

        if (_page == Page.Updates && c.Updates > 0)
        {
            if (Ui.PrimaryButton("Update all"))
            {
                _updateAllClicked = true;
                PluginManager.UpdateAll();
            }
            if (_updateAllClicked && c.SkippedTesting > 0)
            {
                Ui.SameLine(0, 10 * Z);
                Ui.AlignTextToFramePadding();
                Ui.TextDisabled(c.SkippedTesting == 1 ? "1 testing update skipped" : $"{c.SkippedTesting} testing updates skipped");
                if (Ui.IsItemHovered() && PluginManager.SkippedTestingText is { } skipped)
                    Ui.SetTooltip(skipped);
            }
        }
        Ui.Spacing();

        var list = Cards(tags);

        Ui.PushStyleColor(StyleColor.ChildBg, Clear);
        Ui.BeginChild("##cards", Vector2.Zero);
        Ui.PopStyleColor();
        if (list.Count == 0)
        {
            Ui.Spacing();
            Ui.TextDisabled(_search.Length > 0 || _tag > 0 ? "No plugins match."
                : _page switch
                {
                    Page.Installed => "No plugins installed. Open ALL PLUGINS to add some.",
                    Page.Updates => "No updates.",
                    _ => "No plugins found. Open UPDATES and press Check for updates.",
                });
        }
        foreach (var e in list)
        {
            Ui.PushId(e.InternalName);
            Card(e);
            Ui.PopId();
        }
        if (_page == Page.Updates)
            DrawUpdated(tags);
        Ui.EndChild();
    }

    private static List<PluginEntry> _cards = new();
    private static (Page Page, string Search, int Tag, string TagText, string Sort, int Scan, int Epoch) _cardsKey;
    private static (PluginEntry Entry, PluginManifest Display, int State)[] _cardsState = Array.Empty<(PluginEntry, PluginManifest, int)>();
    private static int _cardsCount = -1;

    // The filtered, sorted card list, rebuilt only when the page, a filter or anything the filters and sort read changed.
    private static List<PluginEntry> Cards(string[] tags)
    {
        var key = (_page, _search, _tag, tags[_tag], S.Sort, PluginManager.ScanCount, PluginManager.OfferEpoch);
        var same = key == _cardsKey;
        var n = 0;
        foreach (var e in PluginManager.Entries.Values)
        {
            var state = (e.Installed != null ? 1 : 0) | (e.Error != null ? 2 : 0) | (PluginManager.HoldOf(e) != null ? 4 : 0)
                        | (e.UpdateAvailable ? 8 : 0) | (e.Loaded ? 16 : 0) | (PluginManager.LoadPending(e) ? 32 : 0)
                        | (e.RestartText != null ? 64 : 0) | (e.Content != null ? 128 : 0) | (e.UpdateText != null ? 256 : 0);
            var display = e.Display;
            if (n == _cardsState.Length)
                Array.Resize(ref _cardsState, Math.Max(16, n * 2));
            ref var was = ref _cardsState[n++];
            if (!ReferenceEquals(was.Entry, e) || !ReferenceEquals(was.Display, display) || was.State != state)
            {
                was = (e, display, state);
                same = false;
            }
        }
        if (same && n == _cardsCount)
            return _cards;
        _cardsKey = key;
        _cardsCount = n;
        IEnumerable<PluginEntry> q = PluginManager.Entries.Values;
        q = _page switch
        {
            Page.Installed => q.Where(e => e.Installed != null),
            Page.Updates => q.Where(e => e.UpdateAvailable || e.Content != null),
            _ => q,
        };
        _cards = Sorted(q.Where(e => Matches(e, tags)), S.Sort).ToList();
        return _cards;
    }

    private static bool Matches(PluginEntry e, string[] tags) =>
        (_search.Length == 0 || e.Display.Name.Contains(_search, StringComparison.OrdinalIgnoreCase)
                             || e.Display.Description.Contains(_search, StringComparison.OrdinalIgnoreCase)
                             || e.Display.Tags.Any(t => t.Contains(_search, StringComparison.OrdinalIgnoreCase)))
        && (_tag == 0 || e.Display.Tags.Contains(tags[_tag], StringComparer.OrdinalIgnoreCase));

    internal static IEnumerable<PluginEntry> Sorted(IEnumerable<PluginEntry> q, string sort) => sort switch
    {
        "Status" => q.OrderBy(StatusRank).ThenBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
        "Author" => q.OrderBy(e => e.Display.Author, StringComparer.OrdinalIgnoreCase).ThenBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
        // yyyy-MM-dd orders as text; "" (no listed date) sorts last.
        "Updated" => q.OrderByDescending(UpdatedOn, StringComparer.Ordinal).ThenBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
        _ => q.OrderBy(e => e.Display.Name, StringComparer.OrdinalIgnoreCase),
    };

    // Newest signed-list release date among the offered and the installed version.
    internal static string UpdatedOn(PluginEntry e)
    {
        var best = "";
        Take(e.Remote?.Entry.Released);
        Take(e.ThirdParty?.Entry.Released);
        Take(PluginManager.ListedEntry(e.Display)?.Released);
        return best;

        void Take(string? d)
        {
            if (d != null && string.CompareOrdinal(d, best) > 0 && SignedLists.ValidDate(d))
                best = d;
        }
    }

    private static int StatusRank(PluginEntry e) =>
        e.Error != null || PluginManager.HoldOf(e) != null ? 0 : e.UpdateAvailable || e.RestartText != null || e.Content != null || e.UpdateText != null ? 1 : e.Loaded || PluginManager.LoadPending(e) ? 2 : e.Installed != null ? 3 : 4;

    private static (string Text, Vector4 Color) Status(PluginEntry e) =>
        e.Error != null ? ("ERROR", T.Bad)
        : e.Downloading ? ("DOWNLOADING", T.Accent2)
        : e.Installing ? ("INSTALLING", T.Accent2)
        : PluginManager.HoldOf(e) is { } hold ? (hold.Badge, hold.Bad ? T.Bad : T.Warn)
        : e.Installed == null && e.Offer == null && e.Newest is { } n && PluginManager.RevokedBy(n) != null ? ("REVOKED", T.Bad)
        : e.RestartText != null ? ("RESTART", T.Warn)
        : e.UpdateAvailable || e.Content != null ? ("UPDATE", T.Warn)
        : e.UpdateText != null ? ("WAITING", T.Warn)
        : e.Loaded ? ("ACTIVE", T.Good)
        : PluginManager.LoadPending(e) ? ("LOADING", T.Accent2)
        : e.Installed != null ? ("OFF", T.TextDim)
        : e.Offer == null && e.Remote is { Verified: false } ? ("REFUSED", T.Bad)
        : ("AVAILABLE", T.Accent);

    private const float CardCut = 8f;
    private const Shape.Cut CardCuts = Shape.Cut.TopLeft | Shape.Cut.BottomRight;

    /// <summary>The changelog entries above the installed version; the whole text when no line starts with a version.</summary>
    internal static string NewChanges(string changelog, string installed) => ChangesBetween(changelog, installed, null) ?? changelog;

    // Null when no entry in the range starts with its version.
    internal static string? ChangesBetween(string changelog, string from, string? to)
    {
        var kept = new List<string>();
        var (found, keep) = (false, false);
        foreach (var raw in changelog.Split('\n'))
        {
            var line = raw.Trim();
            var colon = line.IndexOf(':');
            if (colon > 0 && PluginSignature.ValidVersion(line[..colon]))
                (found, keep) = (true, SignedLists.CompareVersions(line[..colon], from) > 0
                                       && (to == null || SignedLists.CompareVersions(line[..colon], to) <= 0));
            if (keep && line.Length > 0)
                kept.Add(line);
        }
        return found && kept.Count > 0 ? string.Join("\n", kept) : null;
    }

    private static void ChangesTooltip(string text)
    {
        Ui.SetNextWindowSize(new Vector2(Math.Min(Ui.CalcTextSize(text).X + 24 * Z, 560 * Z), 0));
        if (!Ui.BeginTooltip())
            return;
        Ui.TextWrapped(text);
        Ui.EndTooltip();
    }

    private static void Card(PluginEntry e)
    {
        var m = e.Display;
        var (status, statusColor) = Status(e);
        Ui.PushStyleColor(StyleColor.ChildBg, Clear);
        Ui.PushStyleColor(BorderColor, Clear);
        // A card may overflow for a frame while it resizes; the wheel must still reach the list.
        Ui.BeginChild("##card", new Vector2(0, 0), ChildFlags.Borders | ChildFlags.AutoResizeY | ChildFlags.AlwaysUseWindowPadding,
            WindowFlags.NoScrollbar | WindowFlags.NoScrollWithMouse);
        Ui.PopStyleColor(2);
        // The size is last frame's, which AutoResizeY keeps; the plate goes under the content.
        var cardPos = Ui.WindowPos;
        var cardSize = Ui.WindowSize;
        var cut = CardCut * Ui.Scale;
        Shape.Fill(cardPos, cardPos + cardSize, cut, CardCuts, Theme.WithAlpha(T.Panel, 0.55f));
        Shape.Outline(cardPos, cardPos + cardSize, cut, CardCuts, Theme.WithAlpha(T.Border, 0.85f), 1f, Shape.WindowInset);
        ChaosGate.Draw.RectFilled(cardPos + new Vector2(1, cut + 1), cardPos + new Vector2(1 + 3 * Ui.Scale, cardSize.Y - 1), statusColor);

        Ui.PushFont(Font.Body, CardTextSize);
        CardIcon(e);
        Heading(m.Name);
        Ui.SameLine(0, 10 * Z);
        Widgets.Badge(status, statusColor);
        OriginBadge(e);
        TestingBadge(e);
        var meta = $"v{m.Version}  //  {m.Author}";
        Ui.PushFont(Font.Mono, CardMetaSize);
        SameLineRight(Ui.CalcTextSize(meta).X);
        Ui.TextDisabled(meta);
        Ui.PopFont();

        if (!S.CompactCards && m.Description.Length > 0)
            Ui.TextWrapped(m.Description);
        if (m.Tags.Length > 0)
        {
            for (var i = 0; i < m.Tags.Length; i++)
            {
                if (i > 0)
                    Ui.SameLine(0, 4 * Z);
                Widgets.Chip(m.Tags[i]);
            }
        }
        if (e.Error != null)
            Ui.TextColored(T.Bad, e.Error);
        if (e.InstallError != null)
            Ui.TextColored(T.Bad, e.InstallError);
        if (e.Error != null || e.InstallError != null)
        {
            if (Ui.SmallButton("Copy error"))
                CopyText(string.Join(Environment.NewLine, new[] { m.Name + " " + m.Version, e.Error, e.InstallError }.Where(x => x != null)));
            Ui.SameLine();
            if (Ui.SmallButton("Open log"))
                OpenLog();
        }
        if (PluginManager.HoldOf(e) is { } held)
            Ui.TextColored(held.Bad ? T.Bad : T.Warn, held.Text);
        else if (e.Installed != null && !e.InstalledOfficial && !PluginManager.ForThisGame(e.Installed))
            Ui.TextColored(T.Warn, "Made for another game version, so it may not work.");
        if (e.UpdateText is { } unfit)
            Ui.TextColored(T.Warn, unfit);
        if (e.RestartText is { } restart)
            Ui.TextColored(T.Warn, restart);
        if (e.ReloadPaused)
            Ui.TextColored(T.Warn, PluginManager.ReloadPausedText);
        if (e.Busy)
        {
            // The status badge shows DOWNLOADING or INSTALLING.
        }
        else if (e.UpdateAvailable)
            Ui.TextColored(T.Warn, $"Version {e.Offer!.Version} is available" + (e.OfferIsRemote ? " from GitHub." : e.OfferIsThirdParty ? $" from {e.ThirdParty!.RepoName}." : "."));
        else if (e.UpdateBlocked)
            Ui.TextColored(T.Warn, $"Version {e.Newest!.Version} {PluginManager.NotOffered(e, e.Newest)}.");
        if (e.Content is { } content)
            Ui.TextColored(T.Warn, content.Text);
        if (e.Remote is { Verified: false } refused)
            Ui.TextColored(T.Bad, $"Version {refused.Entry.Version} from the plugin list was refused: {refused.Problem}.");

        Ui.Spacing();
        if (e.Installed == null && e.Offer == null && e.Newest == null)
        {
            // Nothing installed and nothing offered: no buttons.
        }
        else if (e.Installed == null)
        {
            var accepted = e.Offer != null;
            if (!accepted && e.Error == null && e.Newest is { } newest)
                Ui.TextColored(T.Warn, $"This plugin {PluginManager.NotOffered(e, newest)}.");
            Ui.BeginDisabled(!accepted || e.Busy);
            if (Ui.PrimaryButton("Install"))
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
                        PluginManager.LoadSoon(e);
                    Ui.SameLine();
                }
                if (Ui.Button("Turn off"))
                    PluginManager.SetEnabled(e, false);
            }
            else if (Ui.ToggleButton("enabled", ref enabled))
            {
                PluginManager.SetEnabled(e, enabled);
            }
            if (PluginManager.HasSettings(e))
            {
                Ui.SameLine();
                if (Ui.Button("Settings"))
                    e.SettingsOpen = !e.SettingsOpen;
            }
            if (e.UpdateAvailable && !e.Busy)
            {
                Ui.SameLine();
                if (Ui.PrimaryButton("Update"))
                    PluginManager.InstallOffer(e, false);
                if (Ui.IsItemHovered() && e.Offer is { Changelog.Length: > 0 } offer)
                    ChangesTooltip(NewChanges(offer.Changelog, e.Display.Version));
            }
            else if (e.Content is { } own && !e.Busy)
            {
                // Stays in place while the update runs, so a second click does not land on Uninstall.
                Ui.SameLine();
                Ui.BeginDisabled(own.Start == null);
                if (Ui.PrimaryButton("Update"))
                    PluginManager.StartContent(e);
                Ui.EndDisabled();
            }
            var replacing = PluginManager.IsReplacing(e);
            if (e.NameConflict && !e.Busy)
            {
                Ui.SameLine();
                Ui.BeginDisabled(replacing);
                if (Ui.PrimaryButton("Replace with the official plugin"))
                    PluginManager.ReplaceWithOfficial(e);
                Ui.EndDisabled();
            }
            Ui.SameLine();
            var confirming = _confirmUninstall == e.InternalName;
            Ui.BeginDisabled(replacing);
            var uninstall = Ui.Button(confirming ? "Confirm uninstall" : "Uninstall");
            Ui.EndDisabled();
            if (uninstall)
            {
                if (confirming)
                {
                    var name = e.InternalName;
                    var deleteSettings = _deleteSettings;
                    PluginManager.Uninstall(e);
                    _confirmUninstall = null;
                    _deleteSettings = false;
                    if (e.Installed != null && e.Error != null)
                    {
                        Notifications.Add("Not uninstalled", $"{m.Name}: {e.Error}", NotifyKind.Error);
                    }
                    else
                    {
                        var queued = deleteSettings && SettingsCleanup.Queue(name, m.Name);
                        if (queued)
                            _settingsRecheck = (name, m.Name, Environment.TickCount64 + 3000);
                        else
                            SettingsCleanup.Forget(name);
                        Notifications.Add("Uninstalled", m.Name + (queued ? ", settings will be deleted" : ", settings kept"));
                    }
                }
                else
                {
                    _confirmUninstall = e.InternalName;
                    _deleteSettings = false;
                }
            }
            if (confirming && _confirmUninstall != null)
            {
                Ui.SameLine();
                Ui.Checkbox("Delete its settings too", ref _deleteSettings);
            }
            if (e.Loaded)
            {
                var perf = e.DrawMs.ToString("0.00", System.Globalization.CultureInfo.InvariantCulture) + " ms";
                SameLineRight(Ui.CalcTextSize(perf).X);
                Ui.TextDisabled(perf);
                if (Ui.IsItemHovered())
                    Ui.SetTooltip("Average draw time per frame");
            }
        }

        var expanded = _expanded == e.InternalName;
        // Leading spaces leave room for the expander triangle: right when closed, down when open.
        if (Ui.SmallButton(expanded ? "    Hide details##details" : "    Details##details"))
            _expanded = expanded ? null : e.InternalName;
        Expander(Ui.ItemRectMin, Ui.ItemRectMax, expanded);
        if (expanded)
        {
            Ui.Indent(8 * Z);
            var newer = e.UpdateAvailable ? e.Offer : e.UpdateBlocked ? e.Newest : null;
            if (newer is { Changelog.Length: > 0 })
            {
                Ui.TextColored(T.Accent, $"Changelog {newer.Version}");
                Ui.TextWrapped(newer.Changelog);
            }
            else if (m.Changelog.Length > 0)
            {
                Ui.TextColored(T.Accent, newer != null ? $"Changelog {m.Version}" : "Changelog");
                Ui.TextWrapped(m.Changelog);
            }
            if (PluginManager.Accepts(m.ApiLevel) && PluginManager.Since(m.ApiLevel) is { } since)
                Ui.TextDisabled($"Needs ChaosGate {since} or newer");
            if (m.Clients.Length > 0)
                Ui.TextDisabled("Game version: " + string.Join(", ", m.Clients.Select(c => c.Length == 64 ? c[..12] + "..." : c)));
            ReleaseDetails(m);
            Ui.TextDisabled("Source: " + PluginManager.SourceOf(e));
            TestingOptIn(e);
            if ((e.Installed?.Directory ?? m.Directory).Length > 0)
                Ui.TextDisabled("Folder: " + (e.Installed?.Directory ?? m.Directory));
            if (e.Installed != null && Ui.SmallButton("Open folder"))
                OpenFolder(e.Installed.Directory);
            ReportButton(e);
            Ui.Unindent(8 * Z);
        }

        Ui.PopFont();
        Ui.EndChild();
        Ui.Spacing();
    }

    private static void Expander(Vector2 min, Vector2 max, bool open)
    {
        var r = 3f * Ui.Scale;
        var c = new Vector2(min.X + 8f * Z + r * 1.2f, (min.Y + max.Y) * 0.5f);
        var color = Theme.Mix(T.Text, T.TextDim, 0.5f);
        if (open)
            ChaosGate.Draw.Triangle(c + new Vector2(-r, -r * 0.6f), c + new Vector2(r, -r * 0.6f), c + new Vector2(0, r * 0.9f), color);
        else
            ChaosGate.Draw.Triangle(c + new Vector2(-r * 0.6f, -r), c + new Vector2(r * 0.9f, 0), c + new Vector2(-r * 0.6f, r), color);
    }

    private static void DrawProfiles()
    {
        var profiles = PluginManager.State.Profiles;
        Ui.SetNextItemWidth(260 * Ui.Scale);
        Ui.InputTextWithHint("##newprofile", "Profile name", ref _newProfile, 40);
        var newName = _newProfile.Trim();
        var exists = profiles.ContainsKey(newName);
        if (_confirmSave != null && (!exists || !_confirmSave.Equals(newName, StringComparison.OrdinalIgnoreCase)))
            _confirmSave = null;
        Ui.SameLine();
        Ui.BeginDisabled(newName.Length == 0);
        if (Ui.PrimaryButton(_confirmSave != null ? "Confirm overwrite##saveprofile" : "Save profile##saveprofile"))
        {
            if (exists && _confirmSave == null)
            {
                ClearConfirms();
                _confirmSave = newName;
            }
            else
            {
                SaveProfile(newName);
                _newProfile = "";
                ClearConfirms();
            }
        }
        Ui.EndDisabled();
        if (_confirmSave != null)
        {
            Ui.SameLine(0, 10 * Z);
            Ui.AlignTextToFramePadding();
            Ui.TextColored(T.Warn, "Name already exists.");
        }
        Ui.Spacing();
        if (profiles.Count == 0)
            Ui.TextDisabled("No profiles yet.");
        foreach (var (name, plugins) in profiles.OrderBy(p => p.Key, StringComparer.OrdinalIgnoreCase).ToList())
        {
            Ui.PushId("profile" + name);
            Ui.Dummy(new Vector2(0, 4 * Ui.Scale));
            if (_renaming == name)
                RenameRow(profiles, name);
            else
            {
                Heading(name);
            }
            Ui.TextDisabled(plugins.Count == 0 ? "No plugins" : string.Join(", ", plugins.Select(DisplayName)));
            if (!ProfileSettings.Has(name))
                Ui.TextDisabled("No settings saved.");
            var applying = _confirmApply == name;
            if (Ui.PrimaryButton(applying ? "Confirm apply" : "Apply"))
            {
                ClearConfirms();
                _unsaved = applying ? new List<string>() : PluginManager.UnsavedSettings(name);
                _losesColours = !applying && ProfileSettings.LosesColours(name);
                if (_unsaved.Count > 0 || _losesColours)
                    _confirmApply = name;
                else
                    ApplyProfile(name, plugins);
            }
            Ui.SameLine();
            var replacing = _confirmReplace == name;
            if (Ui.Button(replacing ? "Confirm overwrite##replace" : "Overwrite##replace"))
            {
                ClearConfirms();
                if (replacing)
                    SaveProfile(name);
                else
                    _confirmReplace = name;
            }
            Ui.SameLine();
            if (Ui.Button("Rename"))
            {
                ClearConfirms();
                _renaming = name;
                _renameText = name;
            }
            Ui.SameLine();
            var deleting = _confirmDelete == name;
            if (Ui.Button(deleting ? "Confirm delete" : "Delete"))
            {
                ClearConfirms();
                if (deleting)
                    PluginManager.DeleteProfile(name);
                else
                    _confirmDelete = name;
            }
            if (_confirmApply == name && _losesColours)
                Ui.TextColored(T.Warn, "Your custom theme colours will be lost.");
            if (_confirmApply == name && _unsaved.Count > 0)
                Ui.TextColored(T.Warn, _unsaved.Count == 1 ? $"The current settings of {DisplayName(_unsaved[0])} will be lost."
                    : $"The current settings of {_unsaved.Count} plugins will be lost.");
            Ui.PopId();
        }
    }

    private static void ClearConfirms() => _confirmSave = _confirmApply = _confirmReplace = _confirmDelete = _renaming = null;

    private static void SaveProfile(string name)
    {
        var problem = PluginManager.SaveProfile(name);
        Notifications.Add("Profile saved", problem == null ? name : $"{name}. {problem}", problem == null ? NotifyKind.Success : NotifyKind.Warning);
    }

    private static void ApplyProfile(string name, List<string> plugins)
    {
        var missing = plugins.Where(p => !PluginManager.Entries.TryGetValue(p, out var x) || x.Installed == null).ToList();
        PluginManager.ApplyProfile(name);
        var problem = missing.Count == 0 ? "" : $" Not installed: {string.Join(", ", missing.Select(DisplayName))}.";
        if (!ProfileSettings.Has(name))
            problem += " No settings saved.";
        Notifications.Add("Profile applied", problem == "" ? name : $"{name}.{problem}", problem == "" ? NotifyKind.Success : NotifyKind.Warning);
    }

    private static void RenameRow(Dictionary<string, List<string>> profiles, string name)
    {
        Ui.SetNextItemWidth(260 * Ui.Scale);
        var enter = Ui.InputText("##rename", ref _renameText, 40, InputTextFlags.EnterReturnsTrue);
        var to = _renameText.Trim();
        // The dictionary ignores case, so a case-only change is not a clash.
        var taken = !to.Equals(name, StringComparison.OrdinalIgnoreCase) && profiles.ContainsKey(to);
        Ui.SameLine();
        Ui.BeginDisabled(to.Length == 0 || taken);
        if ((Ui.Button("Save") || enter) && to.Length > 0 && !taken)
        {
            if (to != name)
            {
                PluginManager.RenameProfile(name, to);
            }
            _renaming = null;
        }
        Ui.EndDisabled();
        Ui.SameLine();
        if (Ui.Button("Cancel"))
            _renaming = null;
        if (taken)
        {
            Ui.SameLine(0, 10 * Z);
            Ui.AlignTextToFramePadding();
            Ui.TextColored(T.Warn, "Name taken.");
        }
    }

    // Swatch rows as (saturation, value) over twelve hues, then one grey per row.
    private static readonly (float S, float V)[] BgShades = { (0.55f, 0.10f), (0.55f, 0.18f), (0.45f, 0.30f) };
    private static readonly float[] BgGreys = { 0f, 0.12f, 0.9f };
    private static readonly (float S, float V)[] AccentShades = { (0.40f, 1f), (0.75f, 0.92f), (0.85f, 0.62f) };
    private static readonly float[] AccentGreys = { 1f, 0.65f, 0.35f };

    private static bool ColourPicker(string label, ref Vector4 colour, (float S, float V)[] shades, float[] greys)
    {
        var k = Ui.Scale;
        var changed = false;
        Ui.SetNextItemWidth(220 * k);
        if (Ui.ColorEdit(label, ref colour, false, Ui.ColorEditHsv))
            changed = true;
        var cell = new Vector2(16, 12) * k;
        var gap = 2f * k;
        for (var row = 0; row < shades.Length; row++)
        {
            for (var col = 0; col <= 12; col++)
            {
                if (col > 0)
                    Ui.SameLine(0, gap);
                var c = col < 12 ? Hsv(col / 12f, shades[row].S, shades[row].V) : new Vector4(greys[row], greys[row], greys[row], 1f);
                if (Ui.Selectable($"##{label}{row}_{col}", false, SelectableFlags.None, cell))
                {
                    colour = c;
                    changed = true;
                }
                var min = Ui.ItemRectMin;
                var max = Ui.ItemRectMax;
                ChaosGate.Draw.RectFilled(min, max, c);
                if (Ui.IsItemHovered() || Vector3.Distance(new Vector3(c.X, c.Y, c.Z), new Vector3(colour.X, colour.Y, colour.Z)) < 0.004f)
                    ChaosGate.Draw.Rect(min, max, T.Text, 0, 1.5f);
            }
        }
        return changed;
    }

    private static Vector4 Hsv(float h, float s, float v)
    {
        h *= 6f;
        var k = Vector3.Clamp(new Vector3(MathF.Abs(h - 3f) - 1f, 2f - MathF.Abs(h - 2f), 2f - MathF.Abs(h - 4f)), Vector3.Zero, Vector3.One);
        var c = v * Vector3.Lerp(Vector3.One, k, s);
        return new Vector4(c, 1f);
    }

    private static void DrawAppearance()
    {
        var changed = false;
        var avail = Ui.ContentRegionAvail.X;
        var k = Ui.Scale;
        var w = 196f * k;
        var gap = 8f * Z;
        var perRow = Math.Max(1, (int)((avail + gap) / (w + gap)));
        var customBg = FrameworkSettings.Colour(S.CustomBg) ?? T.Bg;
        var customAccent = FrameworkSettings.Colour(S.CustomAccent) ?? T.Accent;
        var cards = Presets.All.Append(Presets.Custom(customBg, customAccent)).ToArray();
        var current = S.Theme.Equals(Presets.CustomName, StringComparison.OrdinalIgnoreCase) ? Presets.CustomName : Presets.Find(S.Theme).Name;
        for (var i = 0; i < cards.Length; i++)
        {
            var p = cards[i];
            if (i % perRow != 0)
                Ui.SameLine(0, gap);
            var selected = p.Name == current;
            if (Ui.Selectable($"##theme{p.Name}", selected, SelectableFlags.None, new Vector2(w, 52 * k)) && !selected)
            {
                S.Theme = p.Name;
                if (p.Name == Presets.CustomName)
                {
                    // Starts from the colours on screen.
                    S.CustomBg = FrameworkSettings.Floats(customBg);
                    S.CustomAccent = FrameworkSettings.Floats(customAccent);
                }
                changed = true;
            }
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            ChaosGate.Draw.Gradient(min, max, p.Bg, p.Panel, p.Frame, p.Bg);
            ChaosGate.Draw.RectFilled(min, new Vector2(max.X, min.Y + 3 * k), p.Accent);
            ChaosGate.Draw.Hexagon(min + new Vector2(17, 26) * k, 7f * k, p.Accent);
            ChaosGate.Draw.Text(min + new Vector2(30, 15) * k, p.Text, p.Name.ToUpperInvariant(), Font.Display, 17f * k);
            ChaosGate.Draw.RectFilled(max - new Vector2(46, 14) * k, max - new Vector2(30, 6) * k, p.Accent);
            ChaosGate.Draw.RectFilled(max - new Vector2(26, 14) * k, max - new Vector2(10, 6) * k, p.Accent2);
            if (selected)
                ChaosGate.Draw.Rect(min, max, p.Accent, 0, 2f);
        }

        Ui.Dummy(new Vector2(0, 8 * k));
        if (S.Theme.Equals(Presets.CustomName, StringComparison.OrdinalIgnoreCase))
        {
            if (ColourPicker("Background", ref customBg, BgShades, BgGreys))
            {
                S.CustomBg = FrameworkSettings.Floats(customBg);
                changed = true;
            }
            Ui.Dummy(new Vector2(0, 4 * k));
            if (ColourPicker("Accent", ref customAccent, AccentShades, AccentGreys))
            {
                S.CustomAccent = FrameworkSettings.Floats(customAccent);
                changed = true;
            }
            Ui.Dummy(new Vector2(0, 4 * k));
        }

        MenuFade.Exempt = true;
        var opacity = (int)MathF.Round(S.Opacity * 100);
        Ui.SetNextItemWidth(260 * Ui.Scale);
        if (Ui.SliderInt("Background opacity##Opacity", ref opacity, 40, 100, "%d%%")) { S.Opacity = opacity / 100f; changed = true; }
        // Applied on release: resizing while dragging moves the slider under the mouse.
        var scale = _pendingScale ?? (int)MathF.Round(Style.Scale * 100);
        Ui.SetNextItemWidth(260 * Ui.Scale);
        if (Ui.SliderInt("UI size", ref scale, UiScaleMath.MinPercent, UiScaleMath.MaxPercent, "%d%%"))
            _pendingScale = scale;
        MenuFade.Exempt = false;
        if (_pendingScale is int pending && !Keys.LeftButtonDown)
        {
            _pendingScale = null;
            S.UiScale = pending / 100f;
            S.UiScaleAuto = false;
            changed = true;
        }
        Ui.SameLine(0, 12 * k);
        var auto = S.AutoScale;
        if (Ui.Checkbox("Auto##uiscale", ref auto))
        {
            // Off keeps the size on screen; on stores 1 so a framework without the flag still reads Auto.
            S.UiScale = auto ? 1f : Style.Scale;
            S.UiScaleAuto = auto;
            changed = true;
        }
        var scaleWindow = S.ScaleWindow;
        if (Ui.Checkbox("Zoom when the menu is resized##Scale with window", ref scaleWindow)) { S.ScaleWithWindow = scaleWindow; changed = true; }
        var deco = S.Decorations;
        if (Ui.Checkbox("Corner decorations##Ornaments", ref deco)) { S.Decorations = deco; changed = true; }
        var fadeOn = S.FadeWhileAdjusting;
        if (Ui.Checkbox("Fade the menu while a slider is held##Fade while adjusting", ref fadeOn)) { S.FadeWhileAdjusting = fadeOn; changed = true; }
        var compact = S.CompactCards;
        if (Ui.Checkbox("Hide plugin descriptions", ref compact)) { S.CompactCards = compact; changed = true; }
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
        DrawTabs();
        Ui.PushStyleColor(StyleColor.ChildBg, Clear);
        Ui.BeginChild("##settings-body", Vector2.Zero);
        Ui.PopStyleColor();
        switch (_tab)
        {
            case SettingsTab.General:
                DrawGeneral();
                break;
            case SettingsTab.Plugins:
                DrawPluginSettings();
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
        var k = Ui.Scale;
        var start = Ui.CursorScreenPos;
        var right = start.X + Ui.ContentRegionAvail.X;
        for (var i = 0; i < Tabs.Length; i++)
        {
            var (tab, label) = Tabs[i];
            if (i > 0)
                Ui.SameLine(0, 4 * Z);
            Ui.PushFont(Font.Display, TabTextSize);
            var w = Ui.CalcTextSize(label).X + 28 * k;
            var selected = _tab == tab;
            var at = Ui.CursorScreenPos;
            var hovered = !selected && MouseIn(at, at + new Vector2(w, 24 * k));
            Ui.PushStyleColor(StyleColor.Header, Clear);
            Ui.PushStyleColor(StyleColor.Text, MenuText(selected, hovered));
            if (Ui.Selectable($"{label}##tab{tab}", selected, SelectableFlags.None, new Vector2(w, 24 * k)))
            {
                _tab = tab;
                CapturingKey = false;
                ClearConfirms();
            }
            Ui.PopStyleColor(2);
            Ui.PopFont();
            var min = Ui.ItemRectMin;
            var max = Ui.ItemRectMax;
            if (selected)
                ChaosGate.Draw.RectFilled(new Vector2(min.X, max.Y - 2 * k), max, T.Accent);
            if (tab == SettingsTab.Profiles && PluginManager.State.Profiles.Count > 0)
                ChaosGate.Draw.Text(new Vector2(max.X - 12 * k, min.Y + 2 * k), T.TextDim, PluginManager.State.Profiles.Count.ToString(), Font.Mono, 11f * k);
        }
        var y = Ui.ItemRectMax.Y;
        ChaosGate.Draw.Line(new Vector2(start.X, y), new Vector2(right, y), PassiveBar, 1f);
        Ui.Dummy(new Vector2(0, 6 * k));
    }

    private static void DrawGeneral()
    {
        Ui.AlignTextToFramePadding();
        Ui.Text("Menu key");
        Ui.SameLine();
        Ui.TextColored(T.Accent, ToggleKeyName());
        Ui.SameLine();
        if (CapturingKey)
        {
            Ui.TextColored(T.Warn, "Press a key (Esc cancels)");
        }
        else if (Ui.Button("Change"))
        {
            CapturingKey = true;
        }
        var outside = OverlayWindows.Outside;
        if (Ui.Checkbox("Allow windows outside the game", ref outside))
        {
            try { OverlayWindows.Outside = outside; }
            catch (IOException ex) { Notifications.Add("Setting not saved", ex.Message, NotifyKind.Error); }
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Lets windows move outside the game window, also onto another screen.");
        var notify = S.Notifications;
        if (Ui.Checkbox("Show notifications##Notifications", ref notify))
        {
            S.Notifications = notify;
            S.Save();
        }
        var diag = Native.Api->DiagnosticsOpen() != 0;
        if (Ui.Checkbox("Show diagnostics window##Diagnostics window", ref diag))
            Native.Api->SetDiagnosticsOpen(diag ? (byte)1 : (byte)0);
        Ui.Spacing();
        if (Ui.Button("Open data folder"))
            OpenFolder(Host.HomeDir);
    }

    private static void DrawPluginSettings()
    {
        var state = PluginManager.State;
        DrawSources();

        Ui.SeparatorText("Updates");
        Ui.BeginDisabled(!PluginManager.RemoteActive);
        var autoRemote = state.AutoUpdateRemote;
        if (Ui.Checkbox("Install official updates automatically##Auto-install official updates", ref autoRemote))
        {
            state.AutoUpdateRemote = autoRemote;
            PluginManager.SaveState();
        }
        Ui.EndDisabled();
        var autoUpdate = state.AutoUpdate;
        if (Ui.Checkbox("Install updates from the local plugin folder automatically##Auto-install local updates", ref autoUpdate))
        {
            state.AutoUpdate = autoUpdate;
            PluginManager.SaveState();
        }

        Ui.SeparatorText("For plugin makers");
        var local = state.LocalSource;
        if (Ui.Checkbox("Local plugin folder", ref local))
        {
            state.LocalSource = local;
            PluginManager.SourcesChanged();
        }
        if (Ui.IsItemHovered())
            Ui.SetTooltip(PluginManager.AvailableRoot);
        var hotReload = state.HotReload;
        if (Ui.Checkbox("Reload plugins when their files change", ref hotReload))
        {
            state.HotReload = hotReload;
            PluginManager.SaveState();
            if (hotReload)
                PluginManager.MarkFilesChanged();
        }
        if (Ui.Button("Reload all"))
        {
            var count = PluginManager.ReloadAll();
            Notifications.Add("Reloading plugins", $"{count} active");
        }
        Ui.SameLine();
        if (Ui.Button("Open installed plugins folder"))
            OpenFolder(PluginManager.InstalledRoot);

        DrawRepos();
    }

    private static string DisplayName(string plugin) => PluginManager.ShownName(plugin);

    private static void DrawAbout()
    {
        Ui.PushFont(Font.Mono, 14f);
        Ui.Text($"ChaosGate            {Host.Version}");
        Ui.Text($".NET                 {Environment.Version}");
        Ui.Text($"Game version         {Native.ClientVersion()}");
        Ui.Text($"Data folder          {Host.HomeDir}");
        Ui.Text($"Official plugins     {(PluginManager.RemoteActive ? PluginManager.State.RemoteUrl : "off")}");
        Ui.Text($"Local plugin folder  {(PluginManager.State.LocalSource ? PluginManager.AvailableRoot : "off")}");
        Ui.PopFont();
        Ui.Dummy(new Vector2(0, 10 * Ui.Scale));
        Ui.TextWrapped("Plugins never change game files. At the .hack//Epitaph team's request, plugins add no automation, " +
                       "reveal nothing the game hides and replace nothing players earn or buy.");
        Ui.TextDisabled("Not affiliated with the .hack//Epitaph team or the owners of .hack.");
        Ui.Dummy(new Vector2(0, 10 * Ui.Scale));
        if (Ui.Button("Report a problem"))
            PluginManager.OpenIssues();
        if (Ui.IsItemHovered())
            Ui.SetTooltip("Opens the GitHub issues page.");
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

    private static void OpenLog()
    {
        var log = Host.LogPath;
        if (!File.Exists(log))
        {
            OpenFolder(Host.LogDir);
            return;
        }
        try
        {
            Process.Start(new ProcessStartInfo("explorer.exe", "/select,\"" + log + "\"") { UseShellExecute = false })?.Dispose();
        }
        catch (Exception ex)
        {
            Host.Log("could not open the log folder: " + ex.Message);
        }
    }

    // A plugin whose unload finished late may have saved its settings again.
    private static (string Name, string Shown, long Due)? _settingsRecheck;

    private static readonly HashSet<string> _settingsDeferred = new(StringComparer.OrdinalIgnoreCase);

    private static void RecheckDeletedSettings()
    {
        while (SettingsCleanup.Results.TryDequeue(out var done))
        {
            if (done.Outcome != SettingsOutcome.InUse)
                _settingsDeferred.Remove(done.Name);
            if (done.Outcome == SettingsOutcome.InUse && _settingsDeferred.Add(done.Name))
                Notifications.Add("Settings in use", $"{done.Shown}: settings are deleted at the next start");
            else if (done.Outcome == SettingsOutcome.Failed)
                Notifications.Add("Settings not deleted", $"{done.Shown}: the folder could not be deleted", NotifyKind.Error);
        }
        if (_settingsRecheck is not { } r || Environment.TickCount64 < r.Due)
            return;
        _settingsRecheck = null;
        if (!PluginManager.Entries.TryGetValue(r.Name, out var e) || e.Installed == null)
            SettingsCleanup.Queue(r.Name, r.Shown);
    }

    // Win32 clipboard on a worker thread: opening it can wait on another program's window.
    private static void CopyText(string text) =>
        Task.Run(() =>
        {
            if (Clipboard.SetText(text))
                Notifications.Add("Error copied", "");
            else
                Host.Log("could not copy to the clipboard");
        });
}

internal static partial class Clipboard
{
    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool OpenClipboard(nint owner);

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool CloseClipboard();

    [LibraryImport("user32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool EmptyClipboard();

    [LibraryImport("user32.dll")]
    private static partial nint SetClipboardData(uint format, nint data);

    [LibraryImport("kernel32.dll")]
    private static partial nint GlobalAlloc(uint flags, nuint bytes);

    [LibraryImport("kernel32.dll")]
    private static partial nint GlobalLock(nint mem);

    [LibraryImport("kernel32.dll")]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool GlobalUnlock(nint mem);

    [LibraryImport("kernel32.dll")]
    private static partial nint GlobalFree(nint mem);

    private const uint CfUnicodeText = 13, GmemMoveable = 0x0002;

    public static unsafe bool SetText(string text)
    {
        var opened = false;
        for (var i = 0; i < 10 && !(opened = OpenClipboard(0)); i++)
            Thread.Sleep(20);
        if (!opened)
            return false;
        try
        {
            EmptyClipboard();
            var bytes = (nuint)((text.Length + 1) * sizeof(char));
            var mem = GlobalAlloc(GmemMoveable, bytes);
            if (mem == 0)
                return false;
            var p = GlobalLock(mem);
            if (p == 0)
            {
                GlobalFree(mem);
                return false;
            }
            fixed (char* src = text)
                Buffer.MemoryCopy(src, (void*)p, (long)bytes, text.Length * sizeof(char));
            ((char*)p)[text.Length] = '\0';
            GlobalUnlock(mem);
            // On success the clipboard owns the memory.
            if (SetClipboardData(CfUnicodeText, mem) != 0)
                return true;
            GlobalFree(mem);
            return false;
        }
        finally
        {
            CloseClipboard();
        }
    }
}

internal static class Widgets
{
    public static void Badge(string text, Vector4 color)
    {
        Ui.PushFont(Font.Mono, 12f);
        var z = Ui.Zoom;
        var size = Ui.CalcTextSize(text) + new Vector2(12, 4) * z;
        var p = Ui.CursorScreenPos + new Vector2(0, 3) * z;
        Draw.RectFilled(p, p + size, Theme.WithAlpha(color, 0.16f));
        Draw.Rect(p, p + size, Theme.WithAlpha(color, 0.85f));
        Draw.Text(p + new Vector2(6, 2) * z, color, text, Font.Mono);
        Ui.Dummy(size + new Vector2(0, 3) * z);
        Ui.PopFont();
    }

    public static void Chip(string text)
    {
        Ui.PushFont(Font.Mono, 12f);
        var z = Ui.Zoom;
        var size = Ui.CalcTextSize(text) + new Vector2(10, 4) * z;
        var p = Ui.CursorScreenPos;
        var t = Theme.Current;
        Draw.RectFilled(p, p + size, Theme.WithAlpha(t.Accent2, 0.10f));
        Draw.Text(p + new Vector2(5, 2) * z, Theme.Mix(t.Accent2, t.Text, 0.7f), text, Font.Mono);
        Ui.Dummy(size);
        Ui.PopFont();
    }
}

internal static partial class Keys
{
    [LibraryImport("user32.dll")]
    private static partial uint MapVirtualKeyW(uint code, uint mapType);

    [LibraryImport("user32.dll")]
    private static partial short GetAsyncKeyState(int vk);

    // GetAsyncKeyState reads physical buttons; with swapped buttons the primary one is VK_RBUTTON.
    public static bool LeftButtonDown => (GetAsyncKeyState(GetSystemMetrics(23) != 0 ? 0x02 : 0x01) & 0x8000) != 0;

    [LibraryImport("user32.dll")]
    private static partial int GetSystemMetrics(int index);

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
