using System.Diagnostics;
using System.Runtime.InteropServices;

namespace ChaosGate.Launcher;

static class Program
{
    [DllImport("user32.dll")]
    private static extern bool SetForegroundWindow(nint hwnd);

    [DllImport("user32.dll")]
    private static extern bool ShowWindow(nint hwnd, int cmd);

    private static Mutex? _instance;

    [STAThread]
    static void Main(string[] args)
    {
        WineIcu.Apply();
        // Portable data lives in <exe folder>\data, which in the game's folder is the game's own Data folder.
        if (InstallLocator.IsGameFolder(AppContext.BaseDirectory))
        {
            // An update started this exe: confirm it, or the old updater puts the previous version back.
            if (args.Contains(LauncherUpdate.UpdatedArg))
            {
                try { LauncherUpdate.Create().ConfirmStarted(); }
                catch (Exception ex) { Log("update confirm: " + ex); }
            }
            ApplicationConfiguration.Initialize();
            MessageBox.Show("ChaosGate can't run from the game's folder. Unzip ChaosGate into a new, empty folder outside the game's folder and start it from there.",
                "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        if (args.Contains(WineMode.UndoArg))
        {
            ApplicationConfiguration.Initialize();
            var root = LauncherSettings.Load().InstallRoot;
            var client = root.Length == 0 ? "" : GameInstall.Load(root).Client;
            var running = client.Length > 0 && System.Diagnostics.Process.GetProcessesByName(Path.GetFileNameWithoutExtension(client)).Length > 0;
            var text = running ? "Close the game first, then run this again." : WineMode.Undo(client);
            Log("wine undo: " + text);
            MessageBox.Show(text, "ChaosGate", MessageBoxButtons.OK, MessageBoxIcon.Information);
            return;
        }
        var restored = args.Contains(LauncherUpdate.RestoredArg);
        var restoredAgain = args.Contains(LauncherUpdate.RestoredAgainArg);
        var handoff = args.Contains(LauncherUpdate.UpdatedArg) || restored || restoredAgain;
        // An updater's restart must stay in this process: older updaters roll back when it exits early.
        if (!handoff && HandOverToNamedExe(args))
            return;
        _instance = new Mutex(true, @"Local\ChaosGate.Launcher", out var first);
        if (!first && !(handoff && WaitForInstance()))
        {
            ActivateExisting();
            return;
        }

        try
        {
            var updater = LauncherUpdate.Create();
            var restart = (updater.Enabled || updater.HasState) && updater.RecoverAtStartup();
            // The restored launcher may itself be the version that was just moved out; one more start picks up the files on disk.
            string? next = restoredAgain ? null
                : !restored && restart ? LauncherUpdate.RestoredArg
                : restored && LauncherUpdate.DiskVersionDiffers() ? LauncherUpdate.RestoredAgainArg
                : null;
            if (next != null)
            {
                ReleaseInstance();
                LauncherUpdate.StartLauncher(next)?.Dispose();
                return;
            }
        }
        catch (Exception ex)
        {
            Log("update recovery: " + ex);
            LauncherUpdate.SetRecoveryError(ex);
        }

        Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
        Application.ThreadException += (_, e) => Crash(e.Exception, fatal: false);
        AppDomain.CurrentDomain.UnhandledException += (_, e) => Crash(e.ExceptionObject as Exception, fatal: true);
        ApplicationConfiguration.Initialize();
        Log($"ChaosGate {LauncherUpdate.Version}: {HostInfo.Describe()}");
        Application.Run(new MainForm());
    }

    private static bool HandOverToNamedExe(string[] args)
    {
        try
        {
            var self = Environment.ProcessPath;
            if (self == null || !Path.GetFileName(self).Equals(LauncherUpdate.LegacyExeName, StringComparison.OrdinalIgnoreCase))
                return false;
            var named = Path.Combine(Path.GetDirectoryName(self)!, LauncherUpdate.ExeName);
            if (!File.Exists(named))
                return false;
            var psi = new ProcessStartInfo(named) { UseShellExecute = false, WorkingDirectory = Path.GetDirectoryName(self)! };
            foreach (var a in args)
                psi.ArgumentList.Add(a);
            using var p = Process.Start(psi);
            return p != null;
        }
        catch (Exception ex)
        {
            Log("hand-over to " + LauncherUpdate.ExeName + ": " + ex.Message);
            return false;
        }
    }

    // The previous launcher lets go of the instance lock just before it starts this one.
    private static bool WaitForInstance()
    {
        try
        {
            return _instance!.WaitOne(TimeSpan.FromSeconds(15));
        }
        catch (AbandonedMutexException)
        {
            return true;
        }
    }

    /// <summary>Lets another launcher start; call on the UI thread, which owns the lock.</summary>
    public static void ReleaseInstance()
    {
        try
        {
            _instance?.ReleaseMutex();
        }
        catch (ApplicationException)
        {
        }
        _instance?.Dispose();
        _instance = null;
    }

    private static void ActivateExisting()
    {
        using var self = Process.GetCurrentProcess();
        var names = new[] { Path.GetFileNameWithoutExtension(LauncherUpdate.ExeName), Path.GetFileNameWithoutExtension(LauncherUpdate.LegacyExeName) };
        foreach (var p in names.SelectMany(Process.GetProcessesByName))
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

    private static readonly object LogLock = new();
    private static bool _logChecked;

    public static void Log(string line)
    {
        lock (LogLock)
            WriteLog(line);
    }

    private static void WriteLog(string line)
    {
        try
        {
            Directory.CreateDirectory(LauncherSettings.LogDir);
            var path = Path.Combine(LauncherSettings.LogDir, "launcher.log");
            if (!_logChecked)
            {
                _logChecked = true;
                // Past 1 MB the log starts over; the previous one is kept as launcher.old.log.
                if (File.Exists(path) && new FileInfo(path).Length > 1024 * 1024)
                    File.Move(path, Path.Combine(LauncherSettings.LogDir, "launcher.old.log"), overwrite: true);
            }
            line = LogText.HideUser(line, Environment.GetFolderPath(Environment.SpecialFolder.UserProfile));
            var bytes = System.Text.Encoding.UTF8.GetBytes($"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {line}{Environment.NewLine}");
            // An update runs the old and the new launcher at once, and both write here.
            for (var tries = 25; ; tries--)
                try
                {
                    using var f = new FileStream(path, FileMode.Append, FileAccess.Write, FileShare.Read | FileShare.Delete, 1);
                    f.Write(bytes);
                    break;
                }
                catch (IOException) when (tries > 0)
                {
                    Thread.Sleep(4);
                }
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
