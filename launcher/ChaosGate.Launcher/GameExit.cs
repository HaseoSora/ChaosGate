using System.ComponentModel;
using System.Diagnostics;
using System.Diagnostics.Eventing.Reader;
using System.Globalization;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace ChaosGate.Launcher;

/// <summary>Holds a running game to read its exit code.</summary>
public sealed class GameExit : IDisposable
{
    private const uint Synchronize = 0x100000, QueryLimited = 0x1000;
    private readonly SafeProcessHandle _handle;
    private readonly Stopwatch _clock = Stopwatch.StartNew();

    public int Pid { get; }
    public TimeSpan Ran => _clock.Elapsed;

    private GameExit(int pid, SafeProcessHandle handle) => (Pid, _handle) = (pid, handle);

    /// <summary>Null when Windows refuses, as for a game run as administrator.</summary>
    public static GameExit? Open(int pid)
    {
        var handle = OpenProcess(Synchronize | QueryLimited, false, pid);
        if (!handle.IsInvalid)
            return new GameExit(pid, handle);
        Program.Log("game watch: " + new Win32Exception(Marshal.GetLastWin32Error()).Message);
        handle.Dispose();
        return null;
    }

    /// <summary>Null while the game runs.</summary>
    public int? Code() => WaitForSingleObject(_handle, 0) == 0 && GetExitCodeProcess(_handle, out var code) ? code : null;

    /// <summary>A Windows error code or a panic of the client. A normal close gives 0, ending it by force 1 or -1.</summary>
    public static bool IsCrash(int code) => code == 101 || (code < -1 && code != ControlC && !ClientDlls.IsLoadFailure(code));

    private const int ControlC = unchecked((int)0xC000013A);

    /// <summary>A Windows crash record or a panic report of the client since that time.</summary>
    public static bool CrashedSince(DateTime utc, string clientExe, string logsDir)
    {
        try
        {
            var incidents = new DirectoryInfo(Path.Combine(logsDir, "Incidents"));
            if (logsDir.Length > 0 && incidents.Exists && incidents.GetFiles("incident-*.log")
                    .Any(f => f.LastWriteTimeUtc >= utc && StartWatch.Trigger(f) == "PANIC"))
                return true;
            var since = utc.ToString("yyyy-MM-ddTHH:mm:ss.fffZ", CultureInfo.InvariantCulture);
            var query = new EventLogQuery("Application", PathType.LogName,
                $"*[System[Provider[@Name='Application Error'] and EventID=1000 and TimeCreated[@SystemTime>='{since}']]]");
            using var records = new EventLogReader(query);
            while (records.ReadEvent() is { } record)
                using (record)
                    if (record.Properties.Count > 0 && string.Equals(record.Properties[0].Value as string, clientExe, StringComparison.OrdinalIgnoreCase))
                        return true;
        }
        catch (Exception ex)
        {
            Program.Log("crash record: " + ex.Message);
        }
        return false;
    }

    public static string Text(int code) => (code is >= 0 and < 0x10000 ? code.ToString() : $"0x{code:X8}") + unchecked((uint)code) switch
    {
        101 => " (panic)",
        0xC0000005 => " (access violation)",
        0xC000001D => " (illegal instruction)",
        0xC000007B => " (damaged or 32-bit DLL)",
        0xC00000FD => " (stack overflow)",
        0xC0000135 => " (DLL not found)",
        0xC0000139 => " (function missing in a DLL)",
        0xC0000142 => " (DLL failed to start)",
        0xC0000374 => " (heap corruption)",
        0xC0000409 => " (abort)",
        _ => "",
    };

    public void Dispose() => _handle.Dispose();

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern SafeProcessHandle OpenProcess(uint access, bool inherit, int pid);

    [DllImport("kernel32.dll")]
    private static extern uint WaitForSingleObject(SafeProcessHandle handle, uint milliseconds);

    [DllImport("kernel32.dll")]
    private static extern bool GetExitCodeProcess(SafeProcessHandle handle, out int code);
}
