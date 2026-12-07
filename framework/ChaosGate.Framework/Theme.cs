using System.Numerics;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace ChaosGate;

/// <summary>A ChaosGate colour theme. Plugins read it through <see cref="Colors"/>.</summary>
public sealed class Theme
{
    public string Name { get; init; } = "";
    public string Tagline { get; init; } = "";
    public Vector4 Bg { get; init; }
    public Vector4 Panel { get; init; }
    public Vector4 Frame { get; init; }
    public Vector4 FrameHover { get; init; }
    public Vector4 Border { get; init; }
    public Vector4 Text { get; init; }
    public Vector4 TextDim { get; init; }
    public Vector4 Accent { get; init; }
    public Vector4 Accent2 { get; init; }
    public Vector4 Good { get; init; }
    public Vector4 Warn { get; init; }
    public Vector4 Bad { get; init; }

    internal static Theme Current { get; private set; } = Presets.Altimit;

    public static Vector4 Mix(Vector4 a, Vector4 b, float t) => Vector4.Lerp(b, a, t);
    public static Vector4 WithAlpha(Vector4 c, float a) => new(c.X, c.Y, c.Z, a);
    internal static Vector4 Hex(uint rgb, float a = 1f) =>
        new(((rgb >> 16) & 0xFF) / 255f, ((rgb >> 8) & 0xFF) / 255f, (rgb & 0xFF) / 255f, a);

    internal static void Use(Theme t) => Current = t;

    internal Theme WithAccent(Vector4 accent) => new()
    {
        Name = Name, Tagline = Tagline, Bg = Bg, Panel = Panel, Frame = Frame, FrameHover = FrameHover, Border = Border,
        Text = Text, TextDim = TextDim, Accent = accent, Accent2 = Accent2, Good = Good, Warn = Warn, Bad = Bad,
    };
}

internal static class Presets
{
    // Colours sampled from the game's own textures (DATA.BIN xddesk01, xwindow, titleo).
    public static readonly Theme Altimit = new()
    {
        Name = "ALTIMIT", Tagline = "The desktop OS: charcoal and amber",
        Bg = Theme.Hex(0x101010), Panel = Theme.Hex(0x181818), Frame = Theme.Hex(0x2A2A2A), FrameHover = Theme.Hex(0x383838),
        Border = Theme.Hex(0x8A5418), Text = Theme.Hex(0xF2F0EA), TextDim = Theme.Hex(0x8C847A),
        Accent = Theme.Hex(0xE8A040), Accent2 = Theme.Hex(0xF8E8A8),
        Good = Theme.Hex(0x9CD8A0), Warn = Theme.Hex(0xF0C848), Bad = Theme.Hex(0xE86048),
    };

    public static readonly Theme TheWorld = new()
    {
        Name = "The World", Tagline = "Field HUD: navy, teal and cyan",
        Bg = Theme.Hex(0x04121C), Panel = Theme.Hex(0x082840), Frame = Theme.Hex(0x0B3550), FrameHover = Theme.Hex(0x0F4A6A),
        Border = Theme.Hex(0x007098), Text = Theme.Hex(0xF8F8F8), TextDim = Theme.Hex(0x7FA8B8),
        Accent = Theme.Hex(0x00C8E0), Accent2 = Theme.Hex(0xE07030),
        Good = Theme.Hex(0x60E0A0), Warn = Theme.Hex(0xF0C848), Bad = Theme.Hex(0xF06050),
    };

    public static readonly Theme Fragment = new()
    {
        Name = "Fragment", Tagline = "Title screen: olive and copper",
        Bg = Theme.Hex(0x141408), Panel = Theme.Hex(0x24240F), Frame = Theme.Hex(0x3A3A1C), FrameHover = Theme.Hex(0x585830),
        Border = Theme.Hex(0x886030), Text = Theme.Hex(0xF8F0D8), TextDim = Theme.Hex(0xA8A078),
        Accent = Theme.Hex(0xE8C040), Accent2 = Theme.Hex(0xB08048),
        Good = Theme.Hex(0xA8D890), Warn = Theme.Hex(0xF0B848), Bad = Theme.Hex(0xE86A50),
    };

    public static readonly Theme DataBug = new()
    {
        Name = "Data Bug", Tagline = "Black, crimson and a glitch of cyan",
        Bg = Theme.Hex(0x0B0709), Panel = Theme.Hex(0x140B0F), Frame = Theme.Hex(0x22111A), FrameHover = Theme.Hex(0x331824),
        Border = Theme.Hex(0x6E2233), Text = Theme.Hex(0xF5E6EA), TextDim = Theme.Hex(0xA08890),
        Accent = Theme.Hex(0xE8334F), Accent2 = Theme.Hex(0x35E0F0),
        Good = Theme.Hex(0x70E0A0), Warn = Theme.Hex(0xF0B860), Bad = Theme.Hex(0xFF5060),
    };

    public static readonly Theme Classic = new()
    {
        Name = "Classic", Tagline = "Plain dark grey",
        Bg = Theme.Hex(0x0F0F12), Panel = Theme.Hex(0x16161A), Frame = Theme.Hex(0x24242B), FrameHover = Theme.Hex(0x30303A),
        Border = Theme.Hex(0x3C3C48), Text = Theme.Hex(0xE6E6EA), TextDim = Theme.Hex(0x8C8C99),
        Accent = Theme.Hex(0x5A8CE6), Accent2 = Theme.Hex(0xE0A050),
        Good = Theme.Hex(0x78D196), Warn = Theme.Hex(0xEBBF63), Bad = Theme.Hex(0xEB6E6E),
    };

    public static readonly Theme[] All = { Altimit, TheWorld, Fragment, DataBug, Classic };

    public static Theme Find(string name) =>
        All.FirstOrDefault(t => t.Name.Equals(name, StringComparison.OrdinalIgnoreCase)) ?? Altimit;
}

internal sealed class FrameworkSettings
{
    public string Theme { get; set; } = "ALTIMIT";
    public float[]? AccentOverride { get; set; }
    public float Opacity { get; set; } = 0.98f;
    public float Rounding { get; set; }
    public float UiScale { get; set; } = 1f;
    public float PluginTextSize { get; set; } = 15f;
    public bool Decorations { get; set; } = true;
    public bool Notifications { get; set; } = true;
    public bool CompactCards { get; set; }
    public string Sort { get; set; } = "Name";

    [JsonIgnore] private static string Path => System.IO.Path.Combine(Host.HomeDir, "chaosgate.json");

    public static FrameworkSettings Load()
    {
        try
        {
            if (File.Exists(Path))
                return JsonSerializer.Deserialize<FrameworkSettings>(File.ReadAllText(Path), Json.Options) ?? new FrameworkSettings();
        }
        catch (Exception ex)
        {
            Host.Log("chaosgate.json unreadable, using defaults: " + ex.Message);
        }
        return new FrameworkSettings();
    }

    public void Save()
    {
        try
        {
            File.WriteAllText(Path + ".tmp", JsonSerializer.Serialize(this, Json.Options));
            File.Move(Path + ".tmp", Path, overwrite: true);
        }
        catch (Exception ex)
        {
            Host.Log("chaosgate.json could not be saved: " + ex.Message);
        }
    }
}

// Pushes the theme into ImGui's global style; called on the render thread only.
internal static unsafe class Style
{
    public static FrameworkSettings Settings = new();
    private static bool _dirty = true;

    public static void Invalidate() => _dirty = true;

    public static void ApplyIfDirty()
    {
        if (!_dirty)
            return;
        _dirty = false;
        var s = Settings;
        var t = Presets.Find(s.Theme);
        if (s.AccentOverride is { Length: >= 3 } a)
            t = t.WithAccent(new Vector4(a[0], a[1], a[2], 1f));
        Theme.Use(t);

        var op = Math.Clamp(s.Opacity, 0.4f, 1f);
        var accentDim = Theme.Mix(t.Accent, t.Panel, 0.45f);
        var accentSoft = Theme.Mix(t.Accent, t.Panel, 0.25f);
        // ImGuiCol order of ImGui 1.93.1 (ImGuiCol_COUNT = 61).
        Set(0, t.Text);                                       // Text
        Set(1, t.TextDim);                                    // TextDisabled
        Set(2, Theme.WithAlpha(t.Bg, op));                    // WindowBg
        Set(3, Theme.WithAlpha(t.Panel, 0.55f));              // ChildBg
        Set(4, Theme.WithAlpha(t.Bg, Math.Max(op, 0.97f)));   // PopupBg
        Set(5, Theme.WithAlpha(t.Border, 0.85f));             // Border
        Set(6, new Vector4(0, 0, 0, 0));                      // BorderShadow
        Set(7, Theme.WithAlpha(t.Frame, 0.9f));               // FrameBg
        Set(8, t.FrameHover);                                 // FrameBgHovered
        Set(9, accentSoft);                                   // FrameBgActive
        Set(10, Theme.WithAlpha(t.Bg, op));                   // TitleBg
        Set(11, Theme.Mix(t.Accent, t.Bg, 0.22f));            // TitleBgActive
        Set(12, Theme.WithAlpha(t.Bg, 0.7f));                 // TitleBgCollapsed
        Set(13, t.Panel);                                     // MenuBarBg
        Set(14, Theme.WithAlpha(t.Bg, 0.3f));                 // ScrollbarBg
        Set(15, t.Frame);                                     // ScrollbarGrab
        Set(16, t.FrameHover);                                // ScrollbarGrabHovered
        Set(17, accentDim);                                   // ScrollbarGrabActive
        Set(18, t.Accent);                                    // CheckMark
        Set(19, Theme.WithAlpha(t.Accent, 0.25f));            // CheckboxSelectedBg
        Set(20, accentDim);                                   // SliderGrab
        Set(21, t.Accent);                                    // SliderGrabActive
        Set(22, Theme.WithAlpha(t.Frame, 0.95f));             // Button
        Set(23, Theme.Mix(t.Accent, t.Frame, 0.35f));         // ButtonHovered
        Set(24, Theme.Mix(t.Accent, t.Frame, 0.6f));          // ButtonActive
        Set(25, Theme.Mix(t.Accent, t.Panel, 0.22f));         // Header
        Set(26, Theme.Mix(t.Accent, t.Panel, 0.38f));         // HeaderHovered
        Set(27, Theme.Mix(t.Accent, t.Panel, 0.55f));         // HeaderActive
        Set(28, Theme.WithAlpha(t.Border, 0.7f));             // Separator
        Set(29, accentDim);                                   // SeparatorHovered
        Set(30, t.Accent);                                    // SeparatorActive
        Set(31, Theme.WithAlpha(t.Accent, 0.2f));             // ResizeGrip
        Set(32, Theme.WithAlpha(t.Accent, 0.55f));            // ResizeGripHovered
        Set(33, t.Accent);                                    // ResizeGripActive
        Set(34, t.Accent);                                    // InputTextCursor
        Set(35, Theme.Mix(t.Accent, t.Panel, 0.4f));          // TabHovered
        Set(36, t.Frame);                                     // Tab
        Set(37, Theme.Mix(t.Accent, t.Panel, 0.3f));          // TabSelected
        Set(38, t.Accent);                                    // TabSelectedOverline
        Set(39, t.Panel);                                     // TabDimmed
        Set(40, t.Frame);                                     // TabDimmedSelected
        Set(41, accentDim);                                   // TabDimmedSelectedOverline
        Set(42, t.Accent);                                    // PlotLines
        Set(43, t.Accent2);                                   // PlotLinesHovered
        Set(44, t.Accent);                                    // PlotHistogram
        Set(45, t.Accent2);                                   // PlotHistogramHovered
        Set(46, t.Frame);                                     // TableHeaderBg
        Set(47, t.Border);                                    // TableBorderStrong
        Set(48, Theme.WithAlpha(t.Border, 0.45f));            // TableBorderLight
        Set(49, new Vector4(0, 0, 0, 0));                     // TableRowBg
        Set(50, Theme.WithAlpha(t.Frame, 0.35f));             // TableRowBgAlt
        Set(51, t.Accent);                                    // TextLink
        Set(52, Theme.WithAlpha(t.Accent, 0.35f));            // TextSelectedBg
        Set(53, Theme.WithAlpha(t.Border, 0.6f));             // TreeLines
        Set(54, t.Accent2);                                   // DragDropTarget
        Set(55, Theme.WithAlpha(t.Accent2, 0.2f));            // DragDropTargetBg
        Set(56, t.Warn);                                      // UnsavedMarker
        Set(57, t.Accent);                                    // NavCursor
        Set(58, Theme.WithAlpha(t.Accent, 0.7f));             // NavWindowingHighlight
        Set(59, new Vector4(0, 0, 0, 0.35f));                 // NavWindowingDimBg
        Set(60, new Vector4(0, 0, 0, 0.55f));                 // ModalWindowDimBg

        var r = Math.Clamp(s.Rounding, 0f, 12f);
        var p = new StyleParams
        {
            Alpha = 1f,
            WindowRounding = r * 1.5f,
            ChildRounding = r,
            FrameRounding = r,
            PopupRounding = r,
            ScrollbarRounding = r * 2f,
            GrabRounding = r,
            TabRounding = r,
            WindowBorderSize = 1f,
            ChildBorderSize = 1f,
            PopupBorderSize = 1f,
            FrameBorderSize = 0f,
            WindowPadding = new Vec2(12, 10),
            FramePadding = new Vec2(8, 4),
            ItemSpacing = new Vec2(8, 6),
            ItemInnerSpacing = new Vec2(6, 4),
            WindowTitleAlign = new Vec2(0f, 0.5f),
            FontScale = Math.Clamp(s.UiScale, 0.75f, 2f),
        };
        Native.Api->StyleSetParams(&p);
    }

    private static void Set(int idx, Vector4 c) => Native.Api->StyleSetColor(idx, c);
}
