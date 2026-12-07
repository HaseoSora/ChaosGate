using System.Numerics;

namespace ChaosGate;

public enum NotifyKind { Info, Success, Warning, Error }

// Add() is thread-safe; Draw() runs on the render thread.
internal static class Notifications
{
    private sealed record Toast(string Title, string Text, NotifyKind Kind, long Id)
    {
        public double Start = -1;
    }

    private const double Life = 5.5, Fade = 0.6;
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
        var y = display.Y - 24f;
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
            Ui.SetNextWindowPos(new Vector2(display.X - 24f - 340f, y - 64f), Cond.Always);
            Ui.SetNextWindowSize(new Vector2(340f, 0f), Cond.Always);
            if (Ui.Begin($"##toast{items.Length - 1 - i}", WindowFlags.NoDecoration | WindowFlags.NoInputs | WindowFlags.NoSavedSettings
                                               | WindowFlags.NoFocusOnAppearing | WindowFlags.NoNav | WindowFlags.AlwaysAutoResize))
            {
                var pos = Ui.WindowPos;
                var size = Ui.WindowSize;
                ChaosGate.Draw.RectFilled(pos, pos + new Vector2(3f, size.Y), Theme.WithAlpha(accent, alpha));
                ChaosGate.Draw.Hexagon(pos + new Vector2(16f, 17f), 5.5f, Theme.WithAlpha(accent, alpha));
                Ui.Indent(18f);
                Ui.PushFont(Font.Display, 16f);
                Ui.TextColored(Theme.WithAlpha(accent, alpha), toast.Title);
                Ui.PopFont();
                if (toast.Text.Length > 0)
                    Ui.TextWrapped(toast.Text);
                Ui.Unindent(18f);
                y -= size.Y + 8f;
            }
            Ui.End();
            Ui.PopStyleVar();
        }
    }
}
