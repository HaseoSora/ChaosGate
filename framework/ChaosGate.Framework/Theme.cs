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

    internal static Theme Current { get; private set; } = Presets.Original;

    public static Vector4 Mix(Vector4 a, Vector4 b, float t) => Vector4.Lerp(b, a, t);
    public static Vector4 WithAlpha(Vector4 c, float a) => new(c.X, c.Y, c.Z, a);
    internal static Vector4 Hex(uint rgb, float a = 1f) =>
        new(((rgb >> 16) & 0xFF) / 255f, ((rgb >> 8) & 0xFF) / 255f, (rgb & 0xFF) / 255f, a);

    internal static void Use(Theme t) => Current = t;
}

internal static class Presets
{
    public static readonly Theme WordGate = new()
    {
        Name = "Word Gate",
        Bg = Theme.Hex(0x0F1C21), Panel = Theme.Hex(0x182C32), Frame = Theme.Hex(0x1F3A40), FrameHover = Theme.Hex(0x26505A),
        Border = Theme.Hex(0x1F6062), Text = Theme.Hex(0xFEFEFE), TextDim = Theme.Hex(0x7F9A94),
        Accent = Theme.Hex(0x13B3B1), Accent2 = Theme.Hex(0x01B33E),
        Good = Theme.Hex(0x4FD08A), Warn = Theme.Hex(0xE8C25A), Bad = Theme.Hex(0xD0566A),
    };

    public static readonly Theme AltimitOs = new()
    {
        Name = "ALTIMIT OS",
        Bg = Theme.Hex(0x120A04), Panel = Theme.Hex(0x1C1209), Frame = Theme.Hex(0x2A1A0C), FrameHover = Theme.Hex(0x3A2410),
        Border = Theme.Hex(0xCC6733), Text = Theme.Hex(0xF2E6D4), TextDim = Theme.Hex(0x9A7A58),
        Accent = Theme.Hex(0xFE9900), Accent2 = Theme.Hex(0xCC9866),
        Good = Theme.Hex(0x9CD8A0), Warn = Theme.Hex(0xF6E27A), Bad = Theme.Hex(0xE86048),
    };

    public static readonly Theme Original = new()
    {
        Name = "ChaosGate",
        Bg = Theme.Hex(0x0E0B14), Panel = Theme.Hex(0x17121F), Frame = Theme.Hex(0x221B30), FrameHover = Theme.Hex(0x2D2440),
        Border = Theme.Hex(0x4E4270), Text = Theme.Hex(0xF2EEF8), TextDim = Theme.Hex(0x968EAE),
        Accent = Theme.Hex(0x7D69AA), Accent2 = Theme.Hex(0xC8C8CC),
        Good = Theme.Hex(0x8CD8A8), Warn = Theme.Hex(0xF0D070), Bad = Theme.Hex(0xE04848),
    };

    public static readonly Theme GateHacking = new()
    {
        Name = "Gate Hacking",
        Bg = Theme.Hex(0x00070A), Panel = Theme.Hex(0x032024), Frame = Theme.Hex(0x032D30), FrameHover = Theme.Hex(0x0A4448),
        Border = Theme.Hex(0x3CCCCD), Text = Theme.Hex(0xFFFFFF), TextDim = Theme.Hex(0x6A9AB0),
        Accent = Theme.Hex(0x05F3F8), Accent2 = Theme.Hex(0xDBCA38),
        Good = Theme.Hex(0x5AE8A0), Warn = Theme.Hex(0xF4A305), Bad = Theme.Hex(0xFF5A5A),
    };

    public static readonly Theme Crimson = new()
    {
        Name = "R:2 Crimson",
        Bg = Theme.Hex(0x0B090A), Panel = Theme.Hex(0x1E0A0A), Frame = Theme.Hex(0x2E1012), FrameHover = Theme.Hex(0x441419),
        Border = Theme.Hex(0x6E2228), Text = Theme.Hex(0xF5F5F5), TextDim = Theme.Hex(0x8E8786),
        Accent = Theme.Hex(0xD8404A), Accent2 = Theme.Hex(0xE8C46A),
        Good = Theme.Hex(0x7CC8A0), Warn = Theme.Hex(0xF0A050), Bad = Theme.Hex(0xFF6A9A),
    };

    public static readonly Theme Slate = new()
    {
        Name = "Slate",
        Bg = Theme.Hex(0x0F0F12), Panel = Theme.Hex(0x16161A), Frame = Theme.Hex(0x24242B), FrameHover = Theme.Hex(0x30303A),
        Border = Theme.Hex(0x3C3C48), Text = Theme.Hex(0xE6E6EA), TextDim = Theme.Hex(0x8C8C99),
        Accent = Theme.Hex(0x5A8CE6), Accent2 = Theme.Hex(0xE0A050),
        Good = Theme.Hex(0x78D196), Warn = Theme.Hex(0xEBBF63), Bad = Theme.Hex(0xEB6E6E),
    };

    public static readonly Theme[] All = { Original, WordGate, AltimitOs, GateHacking, Crimson, Slate };

    public const string CustomName = "Custom";

    // Built from a background and an accent; the launcher derives the same values.
    public static Theme Custom(Vector4 bg, Vector4 accent)
    {
        var light = Luma(bg) > 0.5f;
        var ink = light ? Theme.Hex(0x141418) : Theme.Hex(0xF2F2F4);
        var lift = light ? Theme.Hex(0x000000) : Theme.Hex(0xFFFFFF);
        Vector4 Step(float l, float t) => Theme.Mix(accent, Theme.Mix(lift, bg, l), t) with { W = 1f };
        return new Theme
        {
            Name = CustomName,
            Bg = bg with { W = 1f }, Panel = Step(0.04f, 0.06f), Frame = Step(0.08f, 0.10f), FrameHover = Step(0.13f, 0.14f),
            Border = Theme.Mix(accent, bg, 0.5f) with { W = 1f }, Text = ink, TextDim = Theme.Mix(ink, bg, 0.55f) with { W = 1f },
            Accent = accent, Accent2 = Theme.Mix(ink, accent, 0.45f) with { W = 1f },
            Good = Slate.Good, Warn = Slate.Warn, Bad = Slate.Bad,
        };
    }

    internal static float Luma(Vector4 c) => 0.2126f * c.X + 0.7152f * c.Y + 0.0722f * c.Z;

    public static Theme Find(string name)
    {
        // Old preset names.
        if (name.Equals("The World", StringComparison.OrdinalIgnoreCase))
            name = "Word Gate";
        else if (name.Equals("Data Bug", StringComparison.OrdinalIgnoreCase))
            name = "Gate Hacking";
        else if (name.Equals("Fragment Disc", StringComparison.OrdinalIgnoreCase) || name.Equals("Original", StringComparison.OrdinalIgnoreCase))
            name = "ChaosGate";
        else if (name.Equals("ALTIMIT", StringComparison.OrdinalIgnoreCase))
            name = "ALTIMIT OS";
        else if (name.Equals("Classic", StringComparison.OrdinalIgnoreCase))
            name = "Slate";
        return All.FirstOrDefault(t => t.Name.Equals(name, StringComparison.OrdinalIgnoreCase)) ?? Original;
    }
}

internal sealed class FrameworkSettings
{
    public string Theme { get; set; } = "ChaosGate";
    public float[]? AccentOverride { get; set; }
    public float[]? CustomBg { get; set; }
    public float[]? CustomAccent { get; set; }
    public float Opacity { get; set; } = 0.98f;
    public float UiScale { get; set; } = 1f;
    public bool? UiScaleAuto { get; set; }
    public float PluginTextSize { get; set; } = 15f;
    public bool Decorations { get; set; } = true;
    public bool FadeWhileAdjusting { get; set; } = true;
    public bool? ScaleWithWindow { get; set; }
    public bool Notifications { get; set; } = true;
    public bool CompactCards { get; set; }
    public string Sort { get; set; } = "Name";

    [JsonIgnore] internal bool AutoScale => UiScaleMath.IsAuto(UiScaleAuto, UiScale);

    // Unset follows this default, so changing it reaches everyone who never touched the checkbox.
    internal const bool ScaleWithWindowDefault = true;
    [JsonIgnore] internal bool ScaleWindow => ScaleWithWindow ?? ScaleWithWindowDefault;

    [JsonIgnore] private static string Path => System.IO.Path.Combine(Host.HomeDir, "chaosgate.json");

    public static FrameworkSettings Load()
    {
        try
        {
            if (File.Exists(Path))
                return Migrate(SafeFile.Read<FrameworkSettings>(Path));
        }
        catch (Exception ex)
        {
            Host.Log("chaosgate.json unreadable, using defaults: " + ex.Message);
        }
        return new FrameworkSettings();
    }

    internal static Vector4? Colour(float[]? c) => c is { Length: >= 3 } ? new Vector4(c[0], c[1], c[2], 1f) : null;

    internal static float[] Floats(Vector4 c) => new[] { c.X, c.Y, c.Z };

    // An accent picked over a preset becomes a Custom theme on that preset's background.
    private static FrameworkSettings Migrate(FrameworkSettings s)
    {
        s.UiScaleAuto = s.AutoScale;
        if (Colour(s.AccentOverride) is not { } accent)
            return s;
        if (!s.Theme.Equals(Presets.CustomName, StringComparison.OrdinalIgnoreCase))
        {
            s.CustomBg = Floats(Presets.Find(s.Theme).Bg);
            s.CustomAccent = Floats(accent);
            s.Theme = Presets.CustomName;
        }
        s.AccentOverride = null;
        return s;
    }

    private sealed record ThemeChoice(string? Theme, float[]? Bg, float[]? Accent);

    private static bool IsCustom(string? theme) => Presets.CustomName.Equals(theme, StringComparison.OrdinalIgnoreCase);

    /// <summary>The theme for a profile. A preset is only its name, so the custom colours stay when it is applied.</summary>
    internal string ThemeText() => IsCustom(Theme) && CustomText() is { } text ? text : JsonSerializer.Serialize(new ThemeChoice(Theme, null, null));

    /// <summary>The custom colours in the same form, also while a preset is in use; null when none were picked.</summary>
    internal string? CustomText() => Colour(CustomBg) == null || Colour(CustomAccent) == null ? null
        : JsonSerializer.Serialize(new ThemeChoice(Presets.CustomName, CustomBg, CustomAccent));

    internal static bool IsCustomText(string text) => ReadTheme(text) is { } t && IsCustom(t.Theme);

    internal void UseTheme(string text)
    {
        if (text == ThemeText() || ReadTheme(text) is not { Theme: { } theme } choice)
            return;
        Theme = theme;
        if (IsCustom(theme) && Colour(choice.Bg) != null && Colour(choice.Accent) != null)
            (CustomBg, CustomAccent) = (choice.Bg, choice.Accent);
        Style.Invalidate();
        Save();
        Host.Log("theme taken from the profile: " + theme);
    }

    private static ThemeChoice? ReadTheme(string text)
    {
        try { return JsonSerializer.Deserialize<ThemeChoice>(text); }
        catch (JsonException) { return null; }
    }

    public void Save()
    {
        try
        {
            SafeFile.Write(Path, JsonSerializer.Serialize(this, Json.Options));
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
    public static readonly Vector2 WindowPadding = new(12, 10), FramePadding = new(8, 4), ItemSpacing = new(8, 6), ItemInnerSpacing = new(6, 4);
    private static bool _dirty = true;
    private static int _autoPercent = 100;

    public static void Invalidate() => _dirty = true;

    public static float Scale => Settings.AutoScale ? _autoPercent / 100f : UiScaleMath.Manual(Settings.UiScale);

    // Restyles only when the rounded size changes, not every frame while the game window is dragged.
    public static void FollowDisplay(float height)
    {
        if (UiScaleMath.AutoPercent(height) is not int p || p == _autoPercent)
            return;
        var before = Scale;
        _autoPercent = p;
        if (Scale == before)
            return;
        _dirty = true;
        Host.Log($"UI size auto {p}% at {height:0} px window height");
    }

    public static void ApplyIfDirty()
    {
        if (!_dirty)
            return;
        _dirty = false;
        var s = Settings;
        var t = s.Theme.Equals(Presets.CustomName, StringComparison.OrdinalIgnoreCase)
            ? Presets.Custom(FrameworkSettings.Colour(s.CustomBg) ?? Presets.Original.Bg, FrameworkSettings.Colour(s.CustomAccent) ?? Presets.Original.Accent)
            : Presets.Find(s.Theme);
        Theme.Use(t);

        var op = Math.Clamp(s.Opacity, 0.4f, 1f);
        // Roles: dimmed accent is the passive bar, full accent the active one; hover moves toward the text colour.
        var accentDim = Theme.Mix(t.Accent, t.Panel, 0.45f);
        var accentSoft = Theme.Mix(t.Accent, t.Panel, 0.25f);
        Vector4 Hover(Vector4 c, float f) => Theme.Mix(t.Text, c, f);
        // ImGuiCol order of the ImGui docking branch (1.93.1, ImGuiCol_COUNT = 63): DockingPreview and DockingEmptyBg sit at 42 and 43.
        Set(0, t.Text);                                       // Text
        Set(1, t.TextDim);                                    // TextDisabled
        Set(2, Theme.WithAlpha(t.Bg, op));                    // WindowBg
        Set(3, Theme.WithAlpha(t.Panel, 0.55f));              // ChildBg
        Set(4, Theme.WithAlpha(t.Bg, Math.Max(op, 0.97f)));   // PopupBg
        Set(5, Theme.WithAlpha(t.Border, 0.85f));             // Border
        Set(6, new Vector4(0, 0, 0, 0));                      // BorderShadow
        Set(7, Theme.WithAlpha(t.Frame, 0.9f));               // FrameBg
        Set(8, Hover(t.Frame, 0.12f));                        // FrameBgHovered
        Set(9, accentSoft);                                   // FrameBgActive
        Set(10, Theme.WithAlpha(t.Bg, op));                   // TitleBg
        Set(11, Theme.Mix(t.Accent, t.Bg, 0.22f));            // TitleBgActive
        Set(12, Theme.WithAlpha(t.Bg, 0.7f));                 // TitleBgCollapsed
        Set(13, t.Panel);                                     // MenuBarBg
        Set(14, Theme.WithAlpha(t.Bg, 0.3f));                 // ScrollbarBg
        Set(15, t.Frame);                                     // ScrollbarGrab
        Set(16, Hover(t.Frame, 0.2f));                        // ScrollbarGrabHovered
        Set(17, accentDim);                                   // ScrollbarGrabActive
        Set(18, t.Accent);                                    // CheckMark
        Set(19, Theme.WithAlpha(t.Frame, 0.9f));              // CheckboxSelectedBg, same as FrameBg so the hexagon mark stands out
        Set(20, accentDim);                                   // SliderGrab
        Set(21, t.Accent);                                    // SliderGrabActive
        Set(22, Theme.WithAlpha(t.Frame, 0.95f));             // Button
        Set(23, Hover(t.Frame, 0.14f));                       // ButtonHovered
        Set(24, Theme.Mix(t.Accent, t.Frame, 0.5f));          // ButtonActive
        Set(25, Theme.Mix(t.Accent, t.Panel, 0.2f));          // Header
        Set(26, Theme.WithAlpha(Hover(t.Panel, 0.1f), 0.9f)); // HeaderHovered
        Set(27, Theme.Mix(t.Accent, t.Panel, 0.45f));         // HeaderActive
        Set(28, Theme.WithAlpha(t.Border, 0.7f));             // Separator
        Set(29, Hover(t.Border, 0.4f));                       // SeparatorHovered
        Set(30, t.Accent);                                    // SeparatorActive
        Set(31, Theme.WithAlpha(t.Accent, 0.2f));             // ResizeGrip
        Set(32, Theme.WithAlpha(t.Text, 0.4f));               // ResizeGripHovered
        Set(33, t.Accent);                                    // ResizeGripActive
        Set(34, t.Accent);                                    // InputTextCursor
        Set(35, Hover(t.Panel, 0.12f));                       // TabHovered
        Set(36, t.Frame);                                     // Tab
        Set(37, Theme.Mix(t.Accent, t.Panel, 0.2f));          // TabSelected
        Set(38, t.Accent);                                    // TabSelectedOverline
        Set(39, t.Panel);                                     // TabDimmed
        Set(40, t.Frame);                                     // TabDimmedSelected
        Set(41, accentDim);                                   // TabDimmedSelectedOverline
        Set(42, Theme.WithAlpha(t.Accent, 0.6f));             // DockingPreview
        Set(43, Theme.WithAlpha(t.Bg, op));                   // DockingEmptyBg
        Set(44, t.Accent);                                    // PlotLines
        Set(45, t.Accent2);                                   // PlotLinesHovered
        Set(46, t.Accent);                                    // PlotHistogram
        Set(47, t.Accent2);                                   // PlotHistogramHovered
        Set(48, t.Frame);                                     // TableHeaderBg
        Set(49, t.Border);                                    // TableBorderStrong
        Set(50, Theme.WithAlpha(t.Border, 0.45f));            // TableBorderLight
        Set(51, new Vector4(0, 0, 0, 0));                     // TableRowBg
        Set(52, Theme.WithAlpha(t.Frame, 0.35f));             // TableRowBgAlt
        Set(53, t.Accent);                                    // TextLink
        Set(54, Theme.WithAlpha(t.Accent, 0.35f));            // TextSelectedBg
        Set(55, Theme.WithAlpha(t.Border, 0.6f));             // TreeLines
        Set(56, t.Accent2);                                   // DragDropTarget
        Set(57, Theme.WithAlpha(t.Accent2, 0.2f));            // DragDropTargetBg
        Set(58, t.Warn);                                      // UnsavedMarker
        Set(59, t.Accent);                                    // NavCursor
        Set(60, Theme.WithAlpha(t.Accent, 0.7f));             // NavWindowingHighlight
        Set(61, new Vector4(0, 0, 0, 0.35f));                 // NavWindowingDimBg
        Set(62, new Vector4(0, 0, 0, 0.55f));                 // ModalWindowDimBg

        // Square corners everywhere, like the launcher.
        var p = new StyleParams
        {
            Alpha = 1f,
            WindowBorderSize = 1f,
            ChildBorderSize = 1f,
            PopupBorderSize = 1f,
            FrameBorderSize = 0f,
            WindowPadding = Style.WindowPadding,
            FramePadding = Style.FramePadding,
            ItemSpacing = Style.ItemSpacing,
            ItemInnerSpacing = Style.ItemInnerSpacing,
            WindowTitleAlign = new Vec2(0f, 0.5f),
            FontScale = Scale,
        };
        Native.Api->StyleSetParams(&p);
    }

    private static void Set(int idx, Vector4 c) => Native.Api->StyleSetColor(idx, c);
}
