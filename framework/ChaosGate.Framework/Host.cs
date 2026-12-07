using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace ChaosGate;

internal static unsafe class Host
{
    public static string HomeDir { get; private set; } = "";
    public static string AppDir { get; private set; } = "";
    public static string Version => typeof(Host).Assembly.GetName().Version?.ToString(3) ?? "?";

    public static void Log(string text)
    {
        var bytes = Encoding.UTF8.GetBytes(text + "\0");
        fixed (byte* p = bytes) Native.Api->Log(p);
    }

    public static void Start()
    {
        HomeDir = new string(Native.Api->HomeDir());
        AppDir = Path.GetDirectoryName(Path.GetDirectoryName(typeof(Host).Assembly.Location)!)!;
        Log($"framework {Version} on .NET {Environment.Version}; plugins in {PluginManager.InstalledRoot}");
        Style.Settings = FrameworkSettings.Load();
        PluginManager.Start();
    }

    private static readonly System.Diagnostics.Stopwatch Timer = new();

    public static void Draw()
    {
        Style.ApplyIfDirty();
        foreach (var e in PluginManager.Active)
        {
            try
            {
                Timer.Restart();
                Native.Api->UiCheckpoint();
                e.PluginContext?.RaiseUpdate();
                e.Instance?.Draw();
                e.DrawMs = e.DrawMs * 0.95 + Timer.Elapsed.TotalMilliseconds * 0.05;
            }
            catch (Exception ex)
            {
                Native.Api->UiRecover();
                PluginManager.Fault(e, ex);
            }
        }
        foreach (var e in PluginManager.Active)
        {
            if (!e.SettingsOpen || e.Instance == null)
                continue;
            try
            {
                Native.Api->UiCheckpoint();
                Ui.SetNextWindowSize(new System.Numerics.Vector2(420, 0), Cond.FirstUseEver);
                Ui.PushFont(Font.Body, Math.Clamp(Style.Settings.PluginTextSize, 12f, 20f));
                if (Ui.Begin($"{e.Display.Name} settings###settings-{e.InternalName}", ref e.SettingsOpen))
                    e.Instance.DrawSettings();
                Ui.End();
                Ui.PopFont();
            }
            catch (Exception ex)
            {
                Native.Api->UiRecover();
                PluginManager.Fault(e, ex);
            }
        }
        try
        {
            if (Native.Api->MenuOpen() != 0)
                Installer.Draw();
            else
                Installer.CapturingKey = false;
        }
        catch (Exception ex)
        {
            Log("installer: " + ex);
        }
        try
        {
            if (Style.Settings.Notifications)
                Notifications.Draw();
        }
        catch (Exception ex)
        {
            Log("notifications: " + ex.Message);
        }
        Installer.SaveIfDue();
        PluginManager.Tick();
        GameMemory.Maintain();
    }

    public static bool WindowMessage(nint hwnd, uint msg, ulong wparam, long lparam, out long result)
    {
        result = 0;
        if (Installer.CapturingKey && (msg == 0x0100 || msg == 0x0104))
        {
            // Modifiers, Caps Lock, Win, Tab, Enter, Space and F4 (Alt+F4) are never toggle keys.
            if (wparam is 0x09 or 0x0D or 0x10 or 0x11 or 0x12 or 0x14 or 0x20 or 0x5B or 0x5C or 0x73 or (>= 0xA0 and <= 0xA5))
                return true;
            Installer.CapturingKey = false;
            if (wparam != 0x1B)
                Native.Api->SetToggleKey((uint)wparam);
            return true;
        }
        var active = PluginManager.Active;
        if (active.Length == 0)
            return false;
        var m = new WindowMessage();
        m.Hwnd = hwnd;
        m.Msg = msg;
        m.WParam = wparam;
        m.LParam = lparam;
        m.Handled = false;
        m.Result = 0;
        foreach (var e in active)
        {
            try
            {
                e.PluginContext?.RaiseWindowMessage(m);
            }
            catch (Exception ex)
            {
                Log($"{e.InternalName}: WindowMessage threw: {ex.Message}");
            }
            if (m.Handled)
            {
                result = m.Result;
                return true;
            }
        }
        return false;
    }
}

public static unsafe class Entry
{
    [UnmanagedCallersOnly]
    public static int Initialize(nint api, nint managed)
    {
        try
        {
            var a = (NativeApi*)api;
            if (a->Version != Native.ApiVersion || a->Size != (uint)sizeof(NativeApi))
                return 2;
            Native.Api = a;
            Host.Start();
            var m = (ManagedApi*)managed;
            m->Draw = &Draw;
            m->WindowMessage = &WindowMessage;
            m->Shutdown = &Shutdown;
            return 0;
        }
        catch (Exception ex)
        {
            try { Host.Log("framework start failed: " + ex); } catch { }
            return 1;
        }
    }

    [UnmanagedCallersOnly]
    private static void Draw()
    {
        try { Host.Draw(); }
        catch (Exception ex) { Host.Log("draw failed: " + ex); }
    }

    [UnmanagedCallersOnly]
    private static byte WindowMessage(nint hwnd, uint msg, ulong wparam, long lparam, long* result)
    {
        try
        {
            if (Host.WindowMessage(hwnd, msg, wparam, lparam, out var r))
            {
                *result = r;
                return 1;
            }
        }
        catch (Exception ex)
        {
            Host.Log("window message failed: " + ex.Message);
        }
        return 0;
    }

    [UnmanagedCallersOnly]
    private static void Shutdown()
    {
        try { GameMemory.ShutdownAll(); }
        catch (Exception ex) { Host.Log("memory shutdown failed: " + ex.Message); }
    }
}
