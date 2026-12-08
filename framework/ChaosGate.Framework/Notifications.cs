using System.Numerics;

namespace ChaosGate;

public enum NotifyKind { Info, Success, Warning, Error }

// Add() is thread-safe; Draw() runs on the render thread.
internal static class Notifications
{
    private sealed record Toast(string Title, string Text, NotifyKind Kind, long Id)
    {
        public double Start = -1;
        public float Height = 64f;
    }

    private const double Life = 5.5, Fade = 0.6;
    private const StyleColor BorderColor = (StyleColor)5;
    private static readonly Vector4 Clear = new(0, 0, 0, 0);
    private static readonly List<Toast> Items = new();
    private static long _next;

    public static void Add(string title, string text, NotifyKind kind = NotifyKind.Info)
    {
        lock (Items)
        {
            Items.Add(new Toast(title, text, kind, Interlocked.Increment(ref _next)));
            if (Items.Count > 6)
                Items.RemoveAt(0);
        }
    }

    public static unsafe void Draw()
    {
        Toast[] items;
        lock (Items)
            items = Items.ToArray();
        if (items.Length == 0)
            return;
        var now = Native.Api->Time();
        var display = Ui.DisplaySize;
        var y = display.Y - 24f * Ui.Scale;
        var t = Theme.Current;
        for (var i = items.Length - 1; i >= 0; i--)
        {
            var toast = items[i];
            if (toast.Start < 0)
                toast.Start = now;
            var age = now - toast.Start;
            if (age > Life)
            {
                lock (Items)
                    Items.Remove(toast);
                continue;
            }
            var alpha = (float)Math.Clamp(Math.Min(age / 0.25, (Life - age) / Fade), 0, 1);
            var accent = toast.Kind switch
            {
                NotifyKind.Success => t.Good,
                NotifyKind.Warning => t.Warn,
                NotifyKind.Error => t.Bad,
                _ => t.Accent,
            };
            Ui.PushStyleVar(StyleVar.Alpha, alpha);
            var k = Ui.Scale;
            Ui.SetNextWindowPos(new Vector2(display.X - 364f * k, y - toast.Height), Cond.Always);
            Ui.SetNextWindowSize(new Vector2(340f * k, 0f), Cond.Always);
            // The chamfered plate replaces ImGui's rectangular background and border.
            Ui.PushStyleColor(StyleColor.WindowBg, Clear);
            Ui.PushStyleColor(BorderColor, Clear);
            var shown = Ui.Begin($"##toast{toast.Id}", WindowFlags.NoDecoration | WindowFlags.NoInputs | WindowFlags.NoSavedSettings
                                                       | WindowFlags.NoFocusOnAppearing | WindowFlags.NoNav | WindowFlags.AlwaysAutoResize);
            Ui.PopStyleColor(2);
            if (shown)
            {
                var pos = Ui.WindowPos;
                var size = Ui.WindowSize;
                var cut = 8f * k;
                var cuts = Shape.Cut.TopLeft | Shape.Cut.BottomRight;
                var op = Math.Clamp(Style.Settings.Opacity, 0.4f, 1f);
                Shape.Fill(pos, pos + size, cut, cuts, Theme.WithAlpha(t.Bg, op * alpha));
                Shape.Outline(pos, pos + size, cut, cuts, Theme.WithAlpha(t.Border, 0.85f * alpha), 1f, Shape.WindowInset);
                ChaosGate.Draw.RectFilled(pos + new Vector2(1f, cut + 1f), pos + new Vector2(1f + 3f * k, size.Y - 1f), Theme.WithAlpha(accent, alpha));
                ChaosGate.Draw.Hexagon(pos + new Vector2(16f, 17f) * k, 5.5f * k, Theme.WithAlpha(accent, alpha));
                Ui.Indent(18f * k);
                Ui.PushFont(Font.Display, 16f);
                Ui.TextColored(Theme.WithAlpha(accent, alpha), toast.Title);
                Ui.PopFont();
                if (toast.Text.Length > 0)
                    Ui.TextWrapped(toast.Text);
                Ui.Unindent(18f * k);
                toast.Height = size.Y;
                y -= size.Y + 8f * k;
            }
            Ui.End();
            Ui.PopStyleVar();
        }
    }
}
