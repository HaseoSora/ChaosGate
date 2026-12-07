using System.Diagnostics;
using System.Runtime.InteropServices;

namespace ChaosGate.Launcher;

static class Program
{
    [DllImport("user32.dll")]
    private static extern bool SetForegroundWindow(nint hwnd);

    [DllImport("user32.dll")]
    private static extern bool ShowWindow(nint hwnd, int cmd);

    [STAThread]
    static void Main()
    {
        using var mutex = new Mutex(true, @"Local\ChaosGate.Launcher", out var first);
        if (!first)
        {
            ActivateExisting();
            return;
        }

        Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
        Application.ThreadException += (_, e) => Crash(e.Exception, fatal: false);
        AppDomain.CurrentDomain.UnhandledException += (_, e) => Crash(e.ExceptionObject as Exception, fatal: true);
        ApplicationConfiguration.Initialize();
        Application.Run(new MainForm());
    }

    private static void ActivateExisting()
    {
        using var self = Process.GetCurrentProcess();
        foreach (var p in Process.GetProcessesByName(self.ProcessName))
        {
            using (p)
            {
                if (p.Id == self.Id || p.MainWindowHandle == 0)
                    continue;
                ShowWindow(p.MainWindowHandle, 9);
                SetForegroundWindow(p.MainWindowHandle);
                return;
            }
        }
    }

    public static void Log(string line)
    {
        try
        {
            Directory.CreateDirectory(LauncherSettings.LogDir);
            File.AppendAllText(Path.Combine(LauncherSettings.LogDir, "launcher.log"), $"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {line}{Environment.NewLine}");
        }
        catch (Exception)
        {
        }
    }

    private static void Crash(Exception? ex, bool fatal)
    {
        Log((fatal ? "FATAL " : "ERROR ") + ex);
        try
        {
            MessageBox.Show("ChaosGate hit an unexpected error" + (fatal ? " and has to close" : "") + ".\n\n" + (ex?.Message ?? "Unknown error")
                            + "\n\nDetails were written to logs\\launcher.log in the ChaosGate data folder.",
                "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Error);
        }
        catch (Exception)
        {
        }
    }
}
