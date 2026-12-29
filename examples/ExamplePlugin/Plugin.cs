using System.Diagnostics;
using System.Numerics;
using ChaosGate;

namespace ExamplePlugin;

// Saved to data\pluginConfigs\ExamplePlugin\config.json. Vector2/Vector4 have no properties and save as {}, so use numbers or arrays.
public sealed class Config
{
    public bool Show { get; set; } = true;
    public float X { get; set; } = 60f;
    public float Y { get; set; } = 60f;
    public bool ShowLocalTime { get; set; } = true;
    public bool ShowSessionTime { get; set; } = true;
    public int ToggleKeyIndex { get; set; } = 2;
    public int BreakReminderMinutes { get; set; } = 0;
    public float[] AccentColour { get; set; } = { 0.55f, 0.85f, 1f, 1f };
}

public sealed class Plugin : IChaosPlugin
{
    private const uint WM_KEYDOWN = 0x100;
    private static readonly string[] KeyNames = { "F5", "F6", "F7", "F8", "F9", "F11" };
    // F10 arrives as WM_SYSKEYDOWN, and F12 hides the game's UI.
    private static readonly int[] KeyCodes = { 0x74, 0x75, 0x76, 0x77, 0x78, 0x7A };

    private PluginContext _ctx = null!;
    private Config _config = new();
    private DateTime _sessionStart;
    private double _nextReminder = -1;
    private double _saveDue = -1;
    private bool _placeNext = true;
    private volatile bool _toggleRequested;

    public bool HasSettings => true;

    public void Initialize(PluginContext context)
    {
        _ctx = context;
        _config = context.LoadConfig<Config>();
        _config.ToggleKeyIndex = Math.Clamp(_config.ToggleKeyIndex, 0, KeyCodes.Length - 1);
        if (_config.AccentColour is not { Length: 4 })
            _config.AccentColour = new Config().AccentColour;
        _sessionStart = Process.GetCurrentProcess().StartTime;
        ScheduleReminder();

        context.WindowMessage += OnWindowMessage;
        context.Update += OnUpdate;
        context.Log.Info("started");
    }

    // Unsubscribe everything: the plugin is unloaded on disable and on every hot reload.
    public void Dispose()
    {
        _ctx.WindowMessage -= OnWindowMessage;
        _ctx.Update -= OnUpdate;
        if (_saveDue >= 0)
            Save();
    }

    // Window thread: only hand work over to the render thread. Set m.Handled to keep a message from the game.
    private void OnWindowMessage(WindowMessage m)
    {
        if (m.Msg != WM_KEYDOWN || (int)(m.WParam & 0xFF) != KeyCodes[_config.ToggleKeyIndex])
            return;
        if (_ctx.Game.TextInputOpen || _ctx.Game.OverlayMenuOpen)
            return;
        if ((m.LParam & (1L << 30)) != 0)
            return;
        _toggleRequested = true;
    }

    // Render thread, every frame, before Draw. Keep it cheap.
    private void OnUpdate()
    {
        var now = _ctx.Game.Time;
        if (_toggleRequested)
        {
            _toggleRequested = false;
            Set(() => _config.Show = !_config.Show);
        }
        if (_saveDue >= 0 && now >= _saveDue)
            Save();
        if (_nextReminder >= 0 && now >= _nextReminder)
        {
            _ctx.Notify("Time for a break", $"You have played for {_config.BreakReminderMinutes} minutes.");
            ScheduleReminder();
        }
    }

    // Render thread, inside the ImGui frame.
    public void Draw()
    {
        if (!_config.Show)
            return;

        if (_placeNext)
        {
            Ui.SetNextWindowPos(new Vector2(_config.X, _config.Y), Cond.Always);
            _placeNext = false;
        }
        Ui.SetNextWindowBgAlpha(0.6f);
        var flags = WindowFlags.AlwaysAutoResize | WindowFlags.NoDecoration | WindowFlags.NoSavedSettings
                    | WindowFlags.NoFocusOnAppearing | WindowFlags.NoNav;

        if (Ui.Begin("Example Plugin###example-plugin", flags))
        {
            var pos = Ui.WindowPos;
            if (pos.X != _config.X || pos.Y != _config.Y)
            {
                _config.X = pos.X;
                _config.Y = pos.Y;
                _saveDue = _ctx.Game.Time + 0.6;
            }

            var accent = new Vector4(_config.AccentColour[0], _config.AccentColour[1], _config.AccentColour[2], _config.AccentColour[3]);
            if (_config.ShowLocalTime)
            {
                Ui.TextColored(Colors.Dim, "Time");
                Ui.SameLine();
                Ui.TextColored(accent, DateTime.Now.ToString("HH:mm"));
            }
            if (_config.ShowSessionTime)
            {
                var played = DateTime.Now - _sessionStart;
                Ui.TextColored(Colors.Dim, "Playing");
                Ui.SameLine();
                Ui.TextColored(accent, $"{(int)played.TotalHours}:{played.Minutes:00}");
            }
        }
        Ui.End();
    }

    // Opened from the plugin manager.
    public void DrawSettings()
    {
        var show = _config.Show;
        if (Ui.Checkbox("Show the clock", ref show))
            Set(() => _config.Show = show);

        var key = _config.ToggleKeyIndex;
        if (Ui.Combo("Show or hide key", ref key, KeyNames))
            Set(() => _config.ToggleKeyIndex = key);

        var local = _config.ShowLocalTime;
        if (Ui.Checkbox("Local time", ref local))
            Set(() => _config.ShowLocalTime = local);

        var session = _config.ShowSessionTime;
        if (Ui.Checkbox("Time played this session", ref session))
            Set(() => _config.ShowSessionTime = session);

        var minutes = _config.BreakReminderMinutes;
        if (Ui.SliderInt("Break reminder (minutes, 0 = off)", ref minutes, 0, 180))
        {
            Set(() => _config.BreakReminderMinutes = minutes);
            ScheduleReminder();
        }

        var c = _config.AccentColour;
        var colour = new Vector4(c[0], c[1], c[2], c[3]);
        if (Ui.ColorEdit("Colour", ref colour))
            Set(() => _config.AccentColour = new[] { colour.X, colour.Y, colour.Z, colour.W });

        if (Ui.Button("Reset position"))
        {
            Set(() => { _config.X = 60f; _config.Y = 60f; });
            _placeNext = true;
        }
        Ui.SameLine();
        if (Ui.Button("Test notification"))
            _ctx.Notify("Example Plugin", "Notifications work.", NotifyKind.Success);
    }

    private void Set(Action change)
    {
        change();
        _saveDue = _ctx.Game.Time + 0.6;
    }

    private void ScheduleReminder() =>
        _nextReminder = _config.BreakReminderMinutes > 0 ? _ctx.Game.Time + _config.BreakReminderMinutes * 60.0 : -1;

    private void Save()
    {
        _saveDue = -1;
        try { _ctx.SaveConfig(_config); }
        catch (Exception ex) { _ctx.Log.Error(ex, "settings could not be saved"); }
    }
}
