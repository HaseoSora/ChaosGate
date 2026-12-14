using System.Numerics;
using System.Text;

namespace ChaosGate;

[Flags]
public enum WindowFlags
{
    None = 0,
    NoTitleBar = 1 << 0,
    NoResize = 1 << 1,
    NoMove = 1 << 2,
    NoScrollbar = 1 << 3,
    NoScrollWithMouse = 1 << 4,
    NoCollapse = 1 << 5,
    AlwaysAutoResize = 1 << 6,
    NoBackground = 1 << 7,
    NoSavedSettings = 1 << 8,
    NoMouseInputs = 1 << 9,
    MenuBar = 1 << 10,
    HorizontalScrollbar = 1 << 11,
    NoFocusOnAppearing = 1 << 12,
    NoBringToFrontOnFocus = 1 << 13,
    NoNavInputs = 1 << 16,
    NoNavFocus = 1 << 17,
    NoNav = NoNavInputs | NoNavFocus,
    NoDecoration = NoTitleBar | NoResize | NoScrollbar | NoCollapse,
    NoInputs = NoMouseInputs | NoNavInputs | NoNavFocus,
}

[Flags]
public enum ChildFlags { None = 0, Borders = 1 << 0, AlwaysUseWindowPadding = 1 << 1, AutoResizeY = 1 << 5 }

public enum Cond { None = 0, Always = 1, Once = 2, FirstUseEver = 4, Appearing = 8 }

/// <summary>Sharp windows draw on top of the game as they are. HUD windows (API level 17) also go through the game's CRT
/// filter while it is on, under the sharp windows; use it for HUD plates, not for menus. The layer belongs to a root window
/// and all its child windows.</summary>
public enum UiLayer { Sharp = 0, Hud = 1 }

public struct WindowOptions
{
    public WindowFlags Flags { get; set; }
    public UiLayer Layer { get; set; }
}

[Flags]
public enum TableFlags
{
    None = 0,
    Resizable = 1 << 0,
    RowBg = 1 << 6,
    BordersInnerH = 1 << 7,
    BordersOuterH = 1 << 8,
    BordersInnerV = 1 << 9,
    BordersOuterV = 1 << 10,
    Borders = BordersInnerH | BordersOuterH | BordersInnerV | BordersOuterV,
    SizingFixedFit = 1 << 13,
    SizingStretchProp = 3 << 13,
    SizingStretchSame = 4 << 13,
}

[Flags]
public enum TableColumnFlags { None = 0, WidthStretch = 1 << 3, WidthFixed = 1 << 4 }

[Flags]
public enum TreeNodeFlags { None = 0, Framed = 1 << 1, DefaultOpen = 1 << 5, SpanAvailWidth = 1 << 11 }

[Flags]
public enum InputTextFlags { None = 0, CharsDecimal = 1 << 0, EnterReturnsTrue = 1 << 6, ReadOnly = 1 << 9, Password = 1 << 10, AutoSelectAll = 1 << 12 }

[Flags]
public enum SelectableFlags { None = 0, SpanAllColumns = 1 << 1, AllowDoubleClick = 1 << 2, Disabled = 1 << 3 }

public enum StyleColor
{
    Text = 0, TextDisabled = 1, WindowBg = 2, ChildBg = 3, FrameBg = 7, CheckMark = 18,
    Button = 22, ButtonHovered = 23, ButtonActive = 24, Header = 25, HeaderHovered = 26, HeaderActive = 27,
}

public enum StyleVar { Alpha = 0, WindowPadding = 2, FramePadding = 11, FrameRounding = 12, ItemSpacing = 14 }

/// <summary>ImGui-style immediate UI. Call only from Draw or DrawSettings (the render thread).</summary>
public static unsafe class Ui
{
    private static NativeApi* A => Native.Api;

    // Two generations, so text that changes every frame ages out. Cached arrays are never reused.
    private static Dictionary<string, byte[]> _cache = new(), _older = new();
    private const int Generation = 2048;
    private static string? _lastText;
    private static byte[] _lastBytes = { 0 };

    // Longer strings are encoded into these in turn: no call pins more than two strings at once.
    private static byte[] _scratchA = new byte[1024], _scratchB = new byte[1024];
    private static bool _scratchFlip;

    internal static byte[] U(string? s)
    {
        s ??= "";
        if (ReferenceEquals(s, _lastText))
        {
            Perf.TextHits++;
            return _lastBytes;
        }
        if (_cache.TryGetValue(s, out var b))
        {
            Perf.TextHits++;
        }
        else if (_older.Remove(s, out b))
        {
            Perf.TextHits++;
            Keep(s, b);
        }
        else if (s.Length > 128)
        {
            Perf.TextLong++;
            return Scratch(s);
        }
        else
        {
            Perf.TextMisses++;
            b = new byte[Encoding.UTF8.GetByteCount(s) + 1];
            Encoding.UTF8.GetBytes(s, 0, s.Length, b, 0);
            Keep(s, b);
        }
        _lastText = s;
        _lastBytes = b;
        return b;
    }

    private static void Keep(string s, byte[] b)
    {
        if (_cache.Count >= Generation)
        {
            (_older, _cache) = (_cache, _older);
            _cache.Clear();
            Perf.TextClears++;
        }
        _cache[s] = b;
    }

    private static byte[] Scratch(string s)
    {
        _scratchFlip = !_scratchFlip;
        ref var buf = ref _scratchFlip ? ref _scratchA : ref _scratchB;
        var need = Encoding.UTF8.GetMaxByteCount(s.Length) + 1;
        if (buf.Length < need)
            buf = new byte[Math.Max(need, buf.Length * 2)];
        var n = Encoding.UTF8.GetBytes(s, 0, s.Length, buf, 0);
        buf[n] = 0;
        return buf;
    }

    // Begin/End depth, so a plugin's extra End cannot close a window the framework opened around it.
    private static int _windows, _windowFloor;

    internal static int Windows => _windows;

    // After ImGui recovery, which may close windows a plugin left open.
    internal static void ResetWindows(int depth, int floor = 0)
    {
        _windows = depth;
        _windowFloor = floor;
    }

    public static bool Begin(string name, WindowFlags flags = WindowFlags.None)
    {
        _windows++;
        fixed (byte* n = U(name)) return A->Begin(n, null, (int)flags) != 0;
    }

    public static bool Begin(string name, ref bool open, WindowFlags flags = WindowFlags.None)
    {
        _windows++;
        byte o = open ? (byte)1 : (byte)0;
        bool r;
        fixed (byte* n = U(name)) r = A->Begin(n, &o, (int)flags) != 0;
        open = o != 0;
        return r;
    }

    /// <summary>Begin with a layer (API level 17). In a HUD window, foreground draws go to the HUD foreground: above the
    /// HUD windows and filtered with them.</summary>
    public static bool Begin(string name, WindowOptions options)
    {
        var r = Begin(name, options.Flags);
        if (options.Layer != UiLayer.Sharp)
            SetWindowLayer(options.Layer);
        return r;
    }

    public static bool Begin(string name, ref bool open, WindowOptions options)
    {
        var r = Begin(name, ref open, options.Flags);
        if (options.Layer != UiLayer.Sharp)
            SetWindowLayer(options.Layer);
        return r;
    }

    /// <summary>Layer of the current window's root window and all its child windows for this frame (API level 17). Call
    /// after Begin, every frame.</summary>
    public static void SetWindowLayer(UiLayer layer) => A->UiSetWindowLayer((int)layer);

    public static void End()
    {
        if (_windows <= _windowFloor)
            return;
        _windows--;
        A->End();
    }

    public static bool BeginChild(string id, Vector2 size = default, ChildFlags childFlags = ChildFlags.None, WindowFlags flags = WindowFlags.None)
    {
        fixed (byte* p = U(id)) return A->BeginChild(p, size, (int)childFlags, (int)flags) != 0;
    }

    public static void EndChild() => A->EndChild();
    public static void SetNextWindowPos(Vector2 pos, Cond cond = Cond.None) => A->SetNextWindowPos(pos, (int)cond);
    public static void SetNextWindowSize(Vector2 size, Cond cond = Cond.None) => A->SetNextWindowSize(size, (int)cond);
    public static void SetNextWindowSizeConstraints(Vector2 min, Vector2 max) => A->SetNextWindowSizeConstraints(min, max);
    public static void SetNextWindowBgAlpha(float alpha) => A->SetNextWindowBgAlpha(alpha);

    public static void Text(string text) { fixed (byte* p = U(text)) A->Text(p); }
    public static void TextColored(Vector4 color, string text) { fixed (byte* p = U(text)) A->TextColored(color, p); }
    public static void TextDisabled(string text) { fixed (byte* p = U(text)) A->TextDisabled(p); }
    public static void TextWrapped(string text) { fixed (byte* p = U(text)) A->TextWrapped(p); }
    public static void LabelText(string label, string text) { fixed (byte* l = U(label)) fixed (byte* t = U(text)) A->LabelText(l, t); }
    public static void BulletText(string text) { fixed (byte* p = U(text)) A->BulletText(p); }
    public static void SetTooltip(string text) { fixed (byte* p = U(text)) A->SetTooltip(p); }

    // Buttons and checkboxes follow the launcher: square 1 px border that brightens toward the text colour on hover, hexagon check mark.
    public static bool Button(string label, Vector2 size = default)
    {
        bool r;
        fixed (byte* p = U(label)) r = A->Button(p, size) != 0;
        ItemBorder(ItemRectMin, ItemRectMax);
        return r;
    }

    public static bool SmallButton(string label)
    {
        bool r;
        fixed (byte* p = U(label)) r = A->SmallButton(p) != 0;
        ItemBorder(ItemRectMin, ItemRectMax);
        return r;
    }

    internal static bool PlainButton(string label, Vector2 size) { fixed (byte* p = U(label)) return A->Button(p, size) != 0; }

    // ImGui draws the button invisibly for layout and input; the chamfered plate and label are drawn over its exact rect.
    // The label is drawn in the given face at the current size, so pass the face that is pushed.
    internal static bool PrimaryButton(string label, Font face = Font.Body, Vector2 size = default)
    {
        PushStyleColor(StyleColor.Button, Clear);
        PushStyleColor(StyleColor.ButtonHovered, Clear);
        PushStyleColor(StyleColor.ButtonActive, Clear);
        PushStyleColor(StyleColor.Text, Clear);
        bool r;
        fixed (byte* p = U(label)) r = A->Button(p, size) != 0;
        PopStyleColor(4);
        var min = ItemRectMin;
        var max = ItemRectMax;
        var t = Theme.Current;
        var off = _disabled > 0;
        var hovered = !off && IsItemHovered();
        var rest = Theme.Mix(t.Accent, t.Frame, 0.4f);
        var fill = off ? Theme.WithAlpha(t.Frame, 0.6f)
            : hovered && Keys.LeftButtonDown ? Theme.Mix(t.Accent, t.Frame, 0.7f)
            : hovered ? Theme.Mix(t.Text, rest, 0.16f)
            : rest;
        var cut = MathF.Min(7f * Scale, (max.Y - min.Y) * 0.4f);
        Shape.Fill(min, max, cut, Shape.Cut.BottomRight, fill);
        Shape.Outline(min, max, cut, Shape.Cut.BottomRight, off ? Theme.WithAlpha(t.Border, 0.6f) : hovered ? Theme.Mix(t.Text, t.Accent, 0.35f) : t.Accent);
        var text = VisibleLabel(label);
        if (text.Length > 0)
        {
            var ts = CalcTextSize(text);
            var at = new Vector2(MathF.Floor((min.X + max.X - ts.X) * 0.5f), MathF.Floor((min.Y + max.Y - ts.Y) * 0.5f));
            Draw.Text(at, off ? t.TextDim : t.Text, text, face);
        }
        return r;
    }

    private static readonly Dictionary<string, string> Visible = new();

    // The part of a label before "##", kept so a button drawn every frame does not cut it again.
    private static string VisibleLabel(string label)
    {
        var hash = label.IndexOf("##", StringComparison.Ordinal);
        if (hash < 0)
            return label;
        if (Visible.TryGetValue(label, out var text))
            return text;
        if (Visible.Count >= 256)
            Visible.Clear();
        return Visible[label] = label[..hash];
    }

    private static readonly Vector4 Clear = new(0, 0, 0, 0);

    public static bool Checkbox(string label, ref bool value)
    {
        byte v = value ? (byte)1 : (byte)0;
        bool r;
        PushStyleColor(StyleColor.CheckMark, Clear);
        fixed (byte* p = U(label)) r = A->Checkbox(p, &v) != 0;
        PopStyleColor();
        value = v != 0;
        var min = ItemRectMin;
        var s = FrameHeight;
        var max = min + new Vector2(s, s);
        ItemBorder(min, max);
        if (value)
            Draw.Hexagon((min + max) * 0.5f, s * 0.3f, _disabled > 0 ? Theme.Current.TextDim : Theme.Current.Accent);
        return r;
    }

    private static void ItemBorder(Vector2 min, Vector2 max)
    {
        var t = Theme.Current;
        Draw.Rect(min, max, _disabled == 0 && IsItemHovered() ? Theme.Mix(t.Text, t.Border, 0.7f) : Theme.WithAlpha(t.Border, 0.85f));
    }

    public static bool RadioButton(string label, bool active) { fixed (byte* p = U(label)) return A->RadioButton(p, active ? (byte)1 : (byte)0) != 0; }

    public static bool Selectable(string label, bool selected = false, SelectableFlags flags = SelectableFlags.None, Vector2 size = default)
    {
        fixed (byte* p = U(label)) return A->Selectable(p, selected ? (byte)1 : (byte)0, (int)flags, size) != 0;
    }

    public static bool SliderFloat(string label, ref float value, float min, float max, string format = "%.2f")
    {
        var lifted = MenuFade.Lift(label);
        bool r;
        fixed (byte* p = U(label)) fixed (byte* f = U(format)) fixed (float* v = &value) r = A->SliderFloat(p, v, min, max, f) != 0;
        MenuFade.After(label, lifted);
        return r;
    }

    public static bool SliderInt(string label, ref int value, int min, int max, string format = "%d")
    {
        var lifted = MenuFade.Lift(label);
        bool r;
        fixed (byte* p = U(label)) fixed (byte* f = U(format)) fixed (int* v = &value) r = A->SliderInt(p, v, min, max, f) != 0;
        MenuFade.After(label, lifted);
        return r;
    }

    public static bool InputInt(string label, ref int value, int step = 1)
    {
        fixed (byte* p = U(label)) fixed (int* v = &value) return A->InputInt(p, v, step) != 0;
    }

    public static bool InputFloat(string label, ref float value, float step = 0f, string format = "%.2f")
    {
        fixed (byte* p = U(label)) fixed (byte* f = U(format)) fixed (float* v = &value) return A->InputFloat(p, v, step, f) != 0;
    }

    public static bool InputText(string label, ref string value, int maxBytes = 256, InputTextFlags flags = InputTextFlags.None) =>
        InputTextCore(label, null, ref value, maxBytes, flags);

    public static bool InputTextWithHint(string label, string hint, ref string value, int maxBytes = 256, InputTextFlags flags = InputTextFlags.None) =>
        InputTextCore(label, hint, ref value, maxBytes, flags);

    // Render thread only, like every Ui call.
    private static byte[] _inputBuf = new byte[257], _inputWas = new byte[257];

    private static bool InputTextCore(string label, string? hint, ref string value, int maxBytes, InputTextFlags flags)
    {
        var size = Math.Max(maxBytes, 1) + 1;
        if (_inputBuf.Length < size)
        {
            _inputBuf = new byte[size];
            _inputWas = new byte[size];
        }
        var buf = _inputBuf.AsSpan(0, size);
        var n = Encoding.UTF8.GetBytes((value ?? "").AsSpan(0, Math.Min((value ?? "").Length, maxBytes)), buf);
        n = Math.Min(n, maxBytes);
        buf[n] = 0;
        buf[..n].CopyTo(_inputWas);
        bool r;
        fixed (byte* l = U(label)) fixed (byte* b = buf)
        {
            if (hint == null)
                r = A->InputText(l, b, size, (int)flags) != 0;
            else
                fixed (byte* h = U(hint)) r = A->InputTextWithHint(l, h, b, size, (int)flags) != 0;
        }
        var len = buf.IndexOf((byte)0);
        if (len < 0)
            len = size;
        // Unchanged bytes decode to the string already held; skip the new string.
        if (len == n && buf[..len].SequenceEqual(_inputWas.AsSpan(0, n)) && value != null && n == Encoding.UTF8.GetByteCount(value))
            return r;
        var text = Encoding.UTF8.GetString(buf[..len]);
        if (text != value)
            value = text;
        return r;
    }

    public static bool Combo(string label, ref int current, IReadOnlyList<string> items)
    {
        var joined = string.Join('\0', items) + "\0";
        fixed (byte* l = U(label)) fixed (byte* i = U(joined)) fixed (int* c = &current) return A->Combo(l, c, i) != 0;
    }

    public static void ProgressBar(float fraction, Vector2 size = default, string? overlay = null)
    {
        if (overlay == null)
            A->ProgressBar(fraction, size, null);
        else
            fixed (byte* o = U(overlay)) A->ProgressBar(fraction, size, o);
    }

    public static bool CollapsingHeader(string label, TreeNodeFlags flags = TreeNodeFlags.None) { fixed (byte* p = U(label)) return A->CollapsingHeader(p, (int)flags) != 0; }
    public static bool TreeNode(string label) { fixed (byte* p = U(label)) return A->TreeNode(p) != 0; }
    public static void TreePop() => A->TreePop();

    public static void Separator() => A->Separator();
    public static void SeparatorText(string text) { fixed (byte* p = U(text)) A->SeparatorText(p); }
    public static void SameLine(float offset = 0f, float spacing = -1f) => A->SameLine(offset, spacing);
    public static void Spacing() => A->Spacing();
    public static void Dummy(Vector2 size) => A->Dummy(size);
    public static void Indent(float width = 0f) => A->Indent(width);
    public static void Unindent(float width = 0f) => A->Unindent(width);
    public static void BeginGroup() => A->BeginGroup();
    public static void EndGroup() => A->EndGroup();
    public static Vector2 ContentRegionAvail => A->ContentRegionAvail();
    public static void SetNextItemWidth(float width) => A->SetNextItemWidth(width);
    public static float FrameHeight => A->FrameHeight();
    public static Vector2 CalcTextSize(string text) { fixed (byte* p = U(text)) return A->CalcTextSize(p); }
    public static void AlignTextToFramePadding() => A->AlignTextToFramePadding();

    public static bool BeginTabBar(string id) { fixed (byte* p = U(id)) return A->BeginTabBar(p, 0) != 0; }
    public static void EndTabBar() => A->EndTabBar();
    public static bool BeginTabItem(string label) { fixed (byte* p = U(label)) return A->BeginTabItem(p, null, 0) != 0; }
    public static void EndTabItem() => A->EndTabItem();

    public static bool BeginTable(string id, int columns, TableFlags flags = TableFlags.None, Vector2 outerSize = default)
    {
        fixed (byte* p = U(id)) return A->BeginTable(p, columns, (int)flags, outerSize) != 0;
    }

    public static void EndTable() => A->EndTable();
    public static void TableSetupColumn(string label, TableColumnFlags flags = TableColumnFlags.None, float width = 0f) { fixed (byte* p = U(label)) A->TableSetupColumn(p, (int)flags, width); }
    public static void TableHeadersRow() => A->TableHeadersRow();
    public static void TableNextRow() => A->TableNextRow();
    public static bool TableNextColumn() => A->TableNextColumn() != 0;

    public static void PushId(string id) { fixed (byte* p = U(id)) A->PushId(p); }
    public static void PopId() => A->PopId();
    public static bool IsItemHovered() => A->IsItemHovered() != 0;
    public static bool IsWindowHovered() => A->IsWindowHovered() != 0;
    public static void PushStyleColor(StyleColor idx, Vector4 color) => A->PushStyleColor((int)idx, color);
    public static void PopStyleColor(int count = 1) => A->PopStyleColor(count);
    public static void PushStyleVar(StyleVar idx, float value) => A->PushStyleVar((int)idx, value);
    public static void PushStyleVar(StyleVar idx, Vector2 value) => A->PushStyleVar2((int)idx, value);
    public static void PopStyleVar(int count = 1) => A->PopStyleVar(count);
    // Disabled scopes are counted so drawn marks can dim. Reset after each plugin call, where ImGui recovery may close scopes.
    private static readonly Stack<bool> DisabledScopes = new();
    private static int _disabled;

    internal static void ResetDisabled()
    {
        DisabledScopes.Clear();
        _disabled = 0;
    }

    public static void BeginDisabled(bool disabled = true)
    {
        A->BeginDisabled(disabled ? (byte)1 : (byte)0);
        DisabledScopes.Push(disabled);
        if (disabled)
            _disabled++;
    }

    public static void EndDisabled()
    {
        A->EndDisabled();
        if (DisabledScopes.TryPop(out var d) && d)
            _disabled--;
    }
    public static void OpenPopup(string id) { fixed (byte* p = U(id)) A->OpenPopup(p); }
    public static bool BeginPopup(string id) { fixed (byte* p = U(id)) return A->BeginPopup(p) != 0; }
    public static bool BeginPopupContextItem(string id) { fixed (byte* p = U(id)) return A->BeginPopupContextItem(p) != 0; }
    public static bool BeginPopupModal(string name, WindowFlags flags = WindowFlags.AlwaysAutoResize) { fixed (byte* p = U(name)) return A->BeginPopupModal(p, null, (int)flags) != 0; }
    public static void EndPopup() => A->EndPopup();
    public static void CloseCurrentPopup() => A->CloseCurrentPopup();

    public static Vector2 WindowPos => A->WindowPos();
    public static Vector2 WindowSize => A->WindowSize();
    public static Vector2 CursorScreenPos { get => A->CursorScreenPos(); set => A->SetCursorScreenPos(value); }
    public static Vector2 ItemRectMin => A->ItemRectMin();
    public static Vector2 ItemRectMax => A->ItemRectMax();
    public static Vector2 DisplaySize => A->DisplaySize();
    public static Vector2 MousePos => A->MousePos();
    public static bool IsItemClicked() => A->IsItemClicked() != 0;
    public static void SetNextWindowFocus() => A->SetNextWindowFocus();
    public static bool BeginTooltip() => A->BeginTooltip() != 0;
    public static void EndTooltip() => A->EndTooltip();

    /// <summary>Size 0 keeps the current size.</summary>
    public static void PushFont(Font font, float size = 0f) => A->PushFont((int)font, size * Zoom);
    public static void PopFont() => A->PopFont();

    public static bool ColorEdit(string label, ref Vector4 color, bool alpha = false)
    {
        var c = stackalloc float[4] { color.X, color.Y, color.Z, color.W };
        bool r;
        fixed (byte* l = U(label)) r = A->ColorEdit4(l, c, alpha ? 0 : 1 << 1) != 0;
        color = new Vector4(c[0], c[1], c[2], alpha ? c[3] : 1f);
        return r;
    }

    // Same factor the "Text and UI size" setting applies to fonts, times the manager's zoom while it draws.
    internal static float Scale => Style.Scale * Zoom;

    // Set only around the manager's own window; plugin code never runs inside it.
    internal static float Zoom = 1f;

    public static bool ToggleButton(string label, ref bool value)
    {
        PushStyleColor(StyleColor.Button, value ? Colors.ToggleOn : Colors.ToggleOff);
        PushStyleColor(StyleColor.ButtonHovered, value ? Colors.ToggleOnHover : Colors.ToggleOffHover);
        var clicked = Button((value ? "On" : "Off") + "##" + label, new Vector2(48f * Scale, 0f));
        PopStyleColor(2);
        if (clicked)
            value = !value;
        return clicked;
    }
}

/// <summary>Colours of the active ChaosGate theme, so plugins match it.</summary>
public static class Colors
{
    public static Vector4 Good => Theme.Current.Good;
    public static Vector4 Warn => Theme.Current.Warn;
    public static Vector4 Bad => Theme.Current.Bad;
    public static Vector4 Dim => Theme.Current.TextDim;
    public static Vector4 Text => Theme.Current.Text;
    public static Vector4 Accent => Theme.Current.Accent;
    public static Vector4 Accent2 => Theme.Current.Accent2;
    /// <summary>The window background colour. API level 13.</summary>
    public static Vector4 Background => Theme.Current.Bg;
    internal static Vector4 ToggleOn => Theme.Mix(Theme.Current.Accent, Theme.Current.Panel, 0.35f);
    internal static Vector4 ToggleOnHover => Theme.Mix(Theme.Current.Text, ToggleOn, 0.16f);
    internal static Vector4 ToggleOff => Theme.Current.Frame;
    internal static Vector4 ToggleOffHover => Theme.Mix(Theme.Current.Text, Theme.Current.Frame, 0.12f);
}

public enum Font { Body = 0, Display = 1, Mono = 2 }

// Truncated rectangles and the two ornaments (triangle pair, double slash). Coordinates are screen pixels.
internal static class Shape
{
    [Flags]
    public enum Cut { None = 0, TopLeft = 1, TopRight = 2, BottomRight = 4, BottomLeft = 8 }

    // ImGui clips a bordered window 1 px inside its rect, so outlines sit 1.5 px in to stay whole.
    public const float WindowInset = 1.5f;

    private static int Points(Span<Vector2> p, Vector2 min, Vector2 max, float c, Cut cut)
    {
        c = MathF.Max(0f, MathF.Min(c, MathF.Min(max.X - min.X, max.Y - min.Y) * 0.5f));
        var n = 0;
        if ((cut & Cut.TopLeft) != 0) { p[n++] = new Vector2(min.X, min.Y + c); p[n++] = new Vector2(min.X + c, min.Y); }
        else p[n++] = min;
        if ((cut & Cut.TopRight) != 0) { p[n++] = new Vector2(max.X - c, min.Y); p[n++] = new Vector2(max.X, min.Y + c); }
        else p[n++] = new Vector2(max.X, min.Y);
        if ((cut & Cut.BottomRight) != 0) { p[n++] = new Vector2(max.X, max.Y - c); p[n++] = new Vector2(max.X - c, max.Y); }
        else p[n++] = max;
        if ((cut & Cut.BottomLeft) != 0) { p[n++] = new Vector2(min.X + c, max.Y); p[n++] = new Vector2(min.X, max.Y - c); }
        else p[n++] = new Vector2(min.X, max.Y);
        return n;
    }

    public static void Fill(Vector2 min, Vector2 max, float c, Cut cut, Vector4 color)
    {
        Span<Vector2> p = stackalloc Vector2[8];
        Draw.Polygon(p[..Points(p, min, max, c, cut)], color);
    }

    public static void Outline(Vector2 min, Vector2 max, float c, Cut cut, Vector4 color, float thickness = 1f, float inset = 0.5f)
    {
        Span<Vector2> p = stackalloc Vector2[8];
        var d = new Vector2(inset, inset);
        Draw.Polyline(p[..Points(p, min + d, max - d, MathF.Max(0f, c - inset * 0.41f), cut)], color, thickness, closed: true);
    }

    // Up triangle with a down triangle below it, shifted right by half a base. Top-left at pos.
    public static void TrianglePair(Vector2 pos, float side, Vector4 color)
    {
        var h = side * 0.866f;
        Draw.Triangle(pos + new Vector2(0, h), pos + new Vector2(side * 0.5f, 0), pos + new Vector2(side, h), color);
        var top = pos.Y + h + side * 0.08f;
        var x = pos.X + side * 0.55f;
        Draw.Triangle(new Vector2(x, top), new Vector2(x + side, top), new Vector2(x + side * 0.5f, top + h), color);
    }

    // Two parallel bars along a bottom-right chamfer of size c, at depths d and 2d inside it.
    public static void DoubleSlash(Vector2 corner, float c, float d, float length, float thickness, Vector4 color)
    {
        var half = length * 0.3536f;
        for (var i = 1; i <= 2; i++)
        {
            var m = (c + d * i) * 0.5f;
            Draw.Line(corner - new Vector2(m - half, m + half), corner - new Vector2(m + half, m - half), color, thickness);
        }
    }
}

/// <summary>Custom drawing on the current window (or on top of everything with foreground: true).</summary>
public static unsafe class Draw
{
    private static NativeApi* A => Native.Api;
    private static int Layer(bool fg) => fg ? 1 : 0;

    // ImGui's style alpha does not reach these calls; set while the faded menu windows draw.
    internal static float Fade = 1f;
    private static Vector4 F(Vector4 c) => Fade < 1f ? c with { W = c.W * Fade } : c;

    public static void Line(Vector2 a, Vector2 b, Vector4 color, float thickness = 1f, bool foreground = false) =>
        A->DrawLine(Layer(foreground), a, b, F(color), thickness);

    public static void Rect(Vector2 min, Vector2 max, Vector4 color, float rounding = 0f, float thickness = 1f, bool foreground = false) =>
        A->DrawRect(Layer(foreground), min, max, F(color), rounding, thickness);

    public static void RectFilled(Vector2 min, Vector2 max, Vector4 color, float rounding = 0f, bool foreground = false) =>
        A->DrawRectFilled(Layer(foreground), min, max, F(color), rounding);

    public static void Gradient(Vector2 min, Vector2 max, Vector4 topLeft, Vector4 topRight, Vector4 bottomRight, Vector4 bottomLeft, bool foreground = false) =>
        A->DrawRectGradient(Layer(foreground), min, max, F(topLeft), F(topRight), F(bottomRight), F(bottomLeft));

    public static void Triangle(Vector2 a, Vector2 b, Vector2 c, Vector4 color, bool foreground = false) =>
        A->DrawTriangleFilled(Layer(foreground), a, b, c, F(color));

    /// <summary>Most points <see cref="Polygon"/> and <see cref="Polyline"/> take; longer spans draw nothing.</summary>
    public const int MaxPolyPoints = 1024;

    /// <summary>Filled convex polygon in either winding, anti-aliased on its outline only, so a translucent fill shows
    /// no inner seams. Needs 3 to <see cref="MaxPolyPoints"/> points. API level 9.</summary>
    public static void Polygon(ReadOnlySpan<Vector2> points, Vector4 color, bool foreground = false)
    {
        if (points.Length is < 3 or > MaxPolyPoints)
            return;
        fixed (Vector2* p = points) A->DrawPolygon(Layer(foreground), (Vec2*)p, points.Length, F(color));
    }

    /// <summary>Connected line through 2 to <see cref="MaxPolyPoints"/> points; closed joins the last point to the first. API level 9.</summary>
    public static void Polyline(ReadOnlySpan<Vector2> points, Vector4 color, float thickness = 1f, bool closed = false, bool foreground = false)
    {
        if (points.Length is < 2 or > MaxPolyPoints)
            return;
        fixed (Vector2* p = points) A->DrawPolyline(Layer(foreground), (Vec2*)p, points.Length, F(color), thickness, closed ? (byte)1 : (byte)0);
    }

    public static void Diamond(Vector2 center, float radius, Vector4 color, bool foreground = false)
    {
        Triangle(center + new Vector2(0, -radius), center + new Vector2(radius, 0), center + new Vector2(0, radius), color, foreground);
        Triangle(center + new Vector2(0, -radius), center + new Vector2(0, radius), center + new Vector2(-radius, 0), color, foreground);
    }

    /// <summary>Flat-topped hexagon, the dot of the .hack logo.</summary>
    public static void Hexagon(Vector2 center, float radius, Vector4 color, bool foreground = false)
    {
        var h = radius * 0.866f;
        Span<Vector2> p = stackalloc Vector2[6];
        p[0] = center + new Vector2(-radius, 0);
        p[1] = center + new Vector2(-radius * 0.5f, -h);
        p[2] = center + new Vector2(radius * 0.5f, -h);
        p[3] = center + new Vector2(radius, 0);
        p[4] = center + new Vector2(radius * 0.5f, h);
        p[5] = center + new Vector2(-radius * 0.5f, h);
        Polygon(p, color, foreground);
    }

    /// <summary>Text with extra space between letters, like the game's title captions.</summary>
    public static float TextSpaced(Vector2 pos, Vector4 color, string text, float spacing, Font font = Font.Body, float size = 0f, bool foreground = false)
    {
        Ui.PushFont(font, size);
        var x = pos.X;
        foreach (var ch in text)
        {
            var s = ch < Ascii.Length ? Ascii[ch] : CharText(ch);
            if (ch != ' ')
                Text(new Vector2(x, pos.Y), color, s, font, 0f, foreground);
            x += Ui.CalcTextSize(s).X + spacing;
        }
        Ui.PopFont();
        return x - pos.X - spacing;
    }

    private static readonly string[] Ascii = Enumerable.Range(0, 128).Select(i => ((char)i).ToString()).ToArray();
    private static readonly Dictionary<char, string> Chars = new();

    private static string CharText(char ch)
    {
        if (!Chars.TryGetValue(ch, out var s))
            Chars[ch] = s = ch.ToString();
        return s;
    }

    public static void Text(Vector2 pos, Vector4 color, string text, Font font = Font.Body, float size = 0f, bool foreground = false)
    {
        fixed (byte* p = Ui.U(text)) A->DrawText(Layer(foreground), pos, F(color), p, (int)font, size);
    }

    /// <summary>Draws a texture into min..max. uv0/uv1 select the part of it (0..1); tint multiplies it (sRGB, white = unchanged).
    /// Nothing is drawn before the first upload or after Dispose. API level 7.</summary>
    public static void Image(GameTexture texture, Vector2 min, Vector2 max, Vector2 uv0, Vector2 uv1, Vector4 tint, bool foreground = false)
    {
        var h = texture.Handle;
        if (h != 0)
            A->DrawImage(Layer(foreground), h, min, max, uv0, uv1, F(tint));
    }

    public static void Image(GameTexture texture, Vector2 min, Vector2 max, bool foreground = false) =>
        Image(texture, min, max, Vector2.Zero, Vector2.One, Vector4.One, foreground);
}
