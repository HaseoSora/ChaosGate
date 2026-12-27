using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Xml;

namespace ChaosGate.Dx12Loader;

// The DX12 renderer has no layer mechanism, so the overlay DLL is loaded into the running client with LoadLibraryW.
// Usage: ChaosGate.Dx12Loader --data <dir> --name <process name>... [--pid <id>] [--since <unix ms>] [--launcher <process name>] [--settings <settings.xml>] [--auto yes] --dll <path>
//        ChaosGate.Dx12Loader --vulkan-devices
// --auto yes: the renderer Automatic in settings.xml counts as DX12.
// Output lines: STATUS <text for the launcher> | LOG <text for the launcher log> | DEVICES <count, -1 when unknown>
// Exit codes: 0 loaded and active, 1 failed, 2 loaded but the overlay did not start.
internal static class Program
{
    internal const int Ok = 0, Failed = 1, Inactive = 2;

    private static readonly TimeSpan FindTimeout = TimeSpan.FromMinutes(4);
    private const int FindPollMs = 100, WindowPollMs = 10, WindowWaitMs = 1000;
    // The official launcher may restart itself, for example after it updated.
    private static readonly TimeSpan LauncherGone = TimeSpan.FromSeconds(15);
    private const uint LoadTimeoutMs = 15000;
    private const int ReadyTimeoutMs = 10000;
    // Once the overlay's init thread runs: its dummy device can take long under Proton or D3DMetal.
    private static readonly TimeSpan StartedReadyTimeout = TimeSpan.FromMinutes(2);

    private static int Main(string[] args)
    {
        Console.OutputEncoding = new UTF8Encoding(false);
        if (args.Length == 1 && args[0] == "--vulkan-devices")
        {
            Console.WriteLine("DEVICES " + VulkanDevices.Count().ToString(System.Globalization.CultureInfo.InvariantCulture));
            return Ok;
        }
        string data = null, dll = null, settings = null, launcher = null;
        var auto = false;
        int? pid = null;
        var since = DateTime.MinValue;
        var names = new List<string>();
        for (var i = 0; i + 1 < args.Length; i += 2)
        {
            switch (args[i])
            {
                case "--data": data = args[i + 1]; break;
                case "--dll": dll = args[i + 1]; break;
                case "--settings": settings = args[i + 1]; break;
                case "--auto": auto = args[i + 1] == "yes"; break;
                case "--launcher": launcher = args[i + 1]; break;
                case "--name": names.Add(args[i + 1]); break;
                case "--pid": pid = int.TryParse(args[i + 1], out var p) ? p : (int?)null; break;
                case "--since":
                    if (long.TryParse(args[i + 1], out var ms))
                        since = DateTimeOffset.FromUnixTimeMilliseconds(ms).UtcDateTime;
                    break;
            }
        }
        if (data == null || dll == null || (names.Count == 0 && pid == null))
            return Fail("The DX12 overlay loader was started wrongly.", "usage: --data <dir> --name <name>... [--pid <id>] [--since <unix ms>] --dll <path>");
        try
        {
            return Run(data, names, pid, since, launcher, Path.GetFullPath(dll), settings, auto);
        }
        catch (Exception ex)
        {
            return Fail("The DX12 overlay could not be loaded. See the launcher log.", ex.GetType().Name + ": " + ex.Message);
        }
    }

    private static int Fail(string status, string log, int code = Failed)
    {
        Console.WriteLine("LOG dx12 overlay: " + log);
        Console.WriteLine("STATUS " + status);
        return code;
    }

    private static int Run(string data, List<string> names, int? pid, DateTime since, string launcher, string dll, string settings, bool auto)
    {
        if (!File.Exists(dll))
            return Fail("Overlay file missing.", "overlay dll not found");
        if (!Environment.Is64BitOperatingSystem || !Environment.Is64BitProcess)
            return Fail("The DX12 overlay needs 64-bit Windows.", "loader is not a 64-bit process");

        var root = Path.GetFullPath(data).TrimEnd('\\') + "\\";
        // Early, the hooks are in before the game uploads its start screen textures, and on macOS (D3DMetal) the factory hooks
        // see the game make its swapchain.
        var early = EarlyInjection(out var earlyWhy);
        if (earlyWhy != null)
            Console.WriteLine("LOG dx12 overlay: " + (early ? "early" : "delayed") + " injection (" + earlyWhy + ")");
        var by = DateTime.UtcNow + FindTimeout;
        var launcherSeen = DateTime.UtcNow;
        Process game = null;
        while (game == null)
        {
            if (DateTime.UtcNow > by)
                return Fail("Game not found; the DX12 overlay was not loaded.", $"no client window under the Data folder within {FindTimeout.TotalMinutes:0} min");
            if (pid is int id && Exited(id))
                return Fail("The game closed before the overlay loaded.", "client exited before its window appeared");
            game = Pick(root, names, pid, since, launcher, out var starting, out var launcherRuns);
            if (game == null && starting.Count > 0)
                game = WaitForWindow(starting, WindowPollMs);
            else if (game == null)
            {
                if (launcherRuns)
                    launcherSeen = DateTime.UtcNow;
                else if (launcher != null && DateTime.UtcNow - launcherSeen > LauncherGone)
                    return Fail("The official launcher closed before the game started.", "the official launcher closed without starting a client; not waiting any longer", Inactive);
                Thread.Sleep(FindPollMs);
            }
        }
        using (game)
        {
            if (Exited(game.Id))
                return Fail("The game closed before the overlay loaded.", "client exited before injection");
            // The renderer can be changed in the official launcher after ChaosGate's Play.
            var backend = settings == null ? null : ReadBackend(settings);
            if (backend != null && !backend.Equals("dx12", StringComparison.OrdinalIgnoreCase)
                && !(auto && (backend.Length == 0 || backend.Equals("auto", StringComparison.OrdinalIgnoreCase))))
                return Fail("The game started with another renderer, so the DX12 overlay was not loaded. Start the game again from ChaosGate to use the overlay.",
                            $"renderer is '{backend}' at game start, not dx12; not loaded", Inactive);
            return Inject(game.Id, dll, !early);
        }
    }

    // CHAOSGATE_DX12_EARLY=on|off|auto; auto means everywhere but under Wine on Linux.
    private static bool EarlyInjection(out string why)
    {
        var host = HostSystem();
        if (host != null)
            Console.WriteLine("LOG dx12 overlay: Wine host system " + host);
        var raw = Environment.GetEnvironmentVariable("CHAOSGATE_DX12_EARLY");
        var mode = (raw ?? "").Trim().ToLowerInvariant();
        why = "CHAOSGATE_DX12_EARLY=" + mode;
        if (mode == "on")
            return true;
        if (mode == "off")
            return false;
        if (mode != "" && mode != "auto")
            Console.WriteLine($"LOG dx12 overlay: CHAOSGATE_DX12_EARLY='{raw}' is not on, off or auto; auto is used");
        // Not tried under Wine on Linux; the hooks wait there.
        why = host == null ? null : host + " host";
        return host == null || host == "Darwin";
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void WineHostVersion(out IntPtr sysname, out IntPtr release);

    // Wine's host kernel name, null on Windows.
    private static string HostSystem()
    {
        var ntdll = GetModuleHandleW("ntdll.dll");
        var fn = ntdll == IntPtr.Zero ? IntPtr.Zero : GetProcAddress(ntdll, "wine_get_host_version");
        if (fn == IntPtr.Zero)
            return null;
        var get = (WineHostVersion)Marshal.GetDelegateForFunctionPointer(fn, typeof(WineHostVersion));
        get(out var sysname, out _);
        return sysname == IntPtr.Zero ? null : Marshal.PtrToStringAnsi(sysname);
    }

    // null when the file cannot be read; the loader then injects as it does without --settings.
    private static string ReadBackend(string path)
    {
        try
        {
            var doc = new XmlDocument { XmlResolver = null };
            doc.Load(path);
            return doc.SelectSingleNode("/settings/backend")?.InnerText.Trim() ?? "";
        }
        catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException || ex is XmlException)
        {
            return null;
        }
    }

    // The newest client under the Data folder that has a main window. starting: clients that match but have no window yet.
    private static Process Pick(string root, List<string> names, int? pid, DateTime since, string launcher, out List<Process> starting, out bool launcherRuns)
    {
        starting = new List<Process>();
        launcherRuns = false;
        var found = new List<Process>();
        if (pid is int id)
        {
            try { found.Add(Process.GetProcessById(id)); }
            catch (ArgumentException) { }
        }
        else
        {
            foreach (var p in Process.GetProcesses())
            {
                var name = p.ProcessName;
                launcherRuns |= launcher != null && name.Equals(launcher, StringComparison.OrdinalIgnoreCase);
                if (names.Contains(name, StringComparer.OrdinalIgnoreCase))
                    found.Add(p);
                else
                    p.Dispose();
            }
        }
        Process best = null;
        var bestStart = DateTime.MinValue;
        foreach (var p in found)
        {
            var start = StartUtc(p.Id);
            var match = UnderDir(p.Id, root) && (since == DateTime.MinValue || start >= since.AddSeconds(-5));
            if (match && HasWindow(p) && (best == null || start > bestStart))
            {
                best?.Dispose();
                best = p;
                bestStart = start;
            }
            else if (match)
                starting.Add(p);
            else
                p.Dispose();
        }
        if (best != null)
        {
            starting.ForEach(p => p.Dispose());
            starting.Clear();
        }
        return best;
    }

    // Watches only these processes, so the short poll does not list every process each time.
    private static Process WaitForWindow(List<Process> starting, int pollMs)
    {
        Process ready = null;
        for (var waited = Stopwatch.StartNew(); ready == null && waited.ElapsedMilliseconds < WindowWaitMs && !starting.All(p => Exited(p.Id));)
        {
            Thread.Sleep(pollMs);
            starting.ForEach(p => p.Refresh());
            ready = starting.FirstOrDefault(HasWindow);
        }
        foreach (var p in starting)
            if (p != ready)
                p.Dispose();
        return ready;
    }

    // Limited access is enough for both, so a client that runs as administrator is still found.
    private static DateTime StartUtc(int pid)
    {
        var h = OpenProcess(ProcessQueryLimitedInformation, false, (uint)pid);
        if (h == IntPtr.Zero)
            return DateTime.MinValue;
        try { return GetProcessTimes(h, out var created, out _, out _, out _) ? DateTime.FromFileTimeUtc(created) : DateTime.MinValue; }
        finally { CloseHandle(h); }
    }

    private static bool Exited(int pid)
    {
        var h = OpenProcess(ProcessQueryLimitedInformation, false, (uint)pid);
        if (h == IntPtr.Zero)
            return Marshal.GetLastWin32Error() != ErrorAccessDenied;
        try { return GetExitCodeProcess(h, out var code) && code != StillActive; }
        finally { CloseHandle(h); }
    }

    private static bool HasWindow(Process p)
    {
        try { return p.MainWindowHandle != IntPtr.Zero; }
        catch (InvalidOperationException) { return false; }
    }

    private static string ImagePath(int pid)
    {
        var h = OpenProcess(ProcessQueryLimitedInformation, false, (uint)pid);
        if (h == IntPtr.Zero)
            return null;
        try
        {
            var sb = new StringBuilder(1024);
            var size = (uint)sb.Capacity;
            return QueryFullProcessImageNameW(h, 0, sb, ref size) ? sb.ToString(0, (int)size) : null;
        }
        finally { CloseHandle(h); }
    }

    // IMAGE_FILE_HEADER.Machine of the exe, 0 when it cannot be read.
    private static ushort ImageMachine(string path)
    {
        if (path == null)
            return 0;
        try
        {
            using (var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            using (var r = new BinaryReader(f))
            {
                if (f.Length < 0x40 || r.ReadUInt16() != 0x5A4D)
                    return 0;
                f.Position = 0x3C;
                var pe = r.ReadUInt32();
                if (pe > f.Length - 6)
                    return 0;
                f.Position = pe;
                return r.ReadUInt32() == 0x00004550 ? r.ReadUInt16() : (ushort)0;
            }
        }
        catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException)
        {
            return 0;
        }
    }

    private static bool UnderDir(int pid, string root)
    {
        var path = ImagePath(pid);
        return path != null && path.StartsWith(root, StringComparison.OrdinalIgnoreCase);
    }

    private static bool ModuleLoaded(int pid, string dll)
    {
        try
        {
            using (var p = Process.GetProcessById(pid))
                foreach (ProcessModule m in p.Modules)
                    using (m)
                        if (string.Equals(m.FileName, dll, StringComparison.OrdinalIgnoreCase))
                            return true;
        }
        catch (Exception ex) when (ex is Win32Exception || ex is InvalidOperationException || ex is ArgumentException) { }
        return false;
    }

    // The overlay starts its DX12 entry when it finds the request event. Its init thread sets the started event first, then
    // ready once its hooks are in, failed when they could not go in, or inert when the Vulkan layer has this process.
    // settle: the overlay waits a moment before its hooks. It changes the shaders at once.
    private static int Inject(int pid, string dll, bool settle)
    {
        using (settle ? new EventWaitHandle(true, EventResetMode.ManualReset, @"Local\ChaosGateDx12Settle." + pid) : null)
        using (var request = new EventWaitHandle(true, EventResetMode.ManualReset, @"Local\ChaosGateDx12Request." + pid))
        using (var started = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ChaosGateDx12Started." + pid))
        using (var ready = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ChaosGateDx12Ready." + pid))
        using (var failed = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ChaosGateDx12Failed." + pid))
        using (var inert = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\ChaosGateDx12Inert." + pid))
        {
            if (!ModuleLoaded(pid, dll))
            {
                var code = Load(pid, dll);
                if (code != Ok)
                    return code;
            }
            var waited = Stopwatch.StartNew();
            var signals = new WaitHandle[] { ready, failed, inert };
            var which = WaitHandle.WaitAny(signals, ReadyTimeoutMs);
            if (which == WaitHandle.WaitTimeout && started.WaitOne(0))
            {
                Console.WriteLine("LOG dx12 overlay: still starting after 10 s; waiting for it");
                while (which == WaitHandle.WaitTimeout && waited.Elapsed < StartedReadyTimeout)
                {
                    if (Exited(pid))
                        return Fail("The game closed before the overlay started.", "client exited while the overlay was starting");
                    which = WaitHandle.WaitAny(signals, 1000);
                }
            }
            if (which == 1)
                return Fail("The DX12 overlay could not start. See the overlay log.", "the overlay could not install its hooks", Inactive);
            if (which == 2)
                return Fail("The DX12 overlay did not load because the Vulkan overlay is already set for this game. See the overlay log.", "the overlay stayed inert (Vulkan layer requested or active)", Inactive);
            if (which == WaitHandle.WaitTimeout)
                return started.WaitOne(0)
                    ? Fail("The DX12 overlay is still starting. See the overlay log.", $"started, no ready signal within {StartedReadyTimeout.TotalMinutes:0} min", Inactive)
                    : Fail("The DX12 overlay loaded but did not start. See the overlay log.", "loaded, no ready signal within 10 s", Inactive);
            var seconds = waited.Elapsed.TotalSeconds;
            Console.WriteLine("LOG dx12 overlay: loaded into the client and active" + (seconds >= ReadyTimeoutMs / 1000.0 ? $" after {seconds:0} s" : ""));
            Console.WriteLine("STATUS DX12 overlay loaded.");
            return Ok;
        }
    }

    private static int Load(int pid, string dll)
    {
        var h = OpenProcess(ProcessCreateThread | ProcessQueryInformation | ProcessVmOperation | ProcessVmWrite | ProcessVmRead, false, (uint)pid);
        if (h == IntPtr.Zero)
        {
            var error = Marshal.GetLastWin32Error();
            return Fail(error == ErrorAccessDenied
                            ? "Windows refused access to the game. If it runs as administrator, turn that off to use the overlay."
                            : "The DX12 overlay could not open the game. See the launcher log.", $"OpenProcess failed ({error})");
        }
        try
        {
            if (!IsWow64Process2(h, out var processMachine, out var nativeMachine))
                return Fail("The DX12 overlay could not check the game. See the launcher log.", $"IsWow64Process2 failed ({Marshal.GetLastWin32Error()})");
            // On ARM64 an emulated x64 process reports no WOW64 machine and the native machine ARM64; the image tells them apart.
            var imageMachine = ImageMachine(ImagePath(pid));
            if (processMachine != 0 || imageMachine != ImageFileMachineAmd64)
                return Fail("The game is not a 64-bit x64 process; the DX12 overlay was not loaded.",
                            $"client machine 0x{processMachine:X4}, image 0x{imageMachine:X4}, system 0x{nativeMachine:X4}");
            if (nativeMachine != ImageFileMachineAmd64)
                Console.WriteLine($"LOG dx12 overlay: x64 client on system 0x{nativeMachine:X4}");

            var bytes = Encoding.Unicode.GetBytes(dll + "\0");
            var mem = VirtualAllocEx(h, IntPtr.Zero, (UIntPtr)bytes.Length, MemCommit | MemReserve, PageReadWrite);
            if (mem == IntPtr.Zero)
                return Fail("The DX12 overlay could not be loaded. See the launcher log.", $"VirtualAllocEx failed ({Marshal.GetLastWin32Error()})");
            var free = true;
            try
            {
                if (!WriteProcessMemory(h, mem, bytes, (UIntPtr)bytes.Length, out var written) || written != (UIntPtr)bytes.Length)
                    return Fail("The DX12 overlay could not be loaded. See the launcher log.", $"WriteProcessMemory failed ({Marshal.GetLastWin32Error()})");
                // kernel32 sits at the same address in every process of a session.
                var loadLibrary = GetProcAddress(GetModuleHandleW("kernel32.dll"), "LoadLibraryW");
                if (loadLibrary == IntPtr.Zero)
                    return Fail("The DX12 overlay could not be loaded. See the launcher log.", "LoadLibraryW not found");
                var thread = CreateRemoteThread(h, IntPtr.Zero, UIntPtr.Zero, loadLibrary, mem, 0, out _);
                if (thread == IntPtr.Zero)
                    return Fail("The DX12 overlay was blocked. See the launcher log.",
                                $"CreateRemoteThread failed ({Marshal.GetLastWin32Error()}); security software may block it");
                try
                {
                    if (WaitForSingleObject(thread, LoadTimeoutMs) != 0)
                    {
                        // The thread may still read the path.
                        free = false;
                        return Fail("The DX12 overlay did not load in time. See the launcher log.", $"LoadLibraryW did not return within {LoadTimeoutMs / 1000} s");
                    }
                    GetExitCodeThread(thread, out var code);
                    if (code == 0 && !ModuleLoaded(pid, dll))
                        return Fail("The DX12 overlay could not be loaded. See the launcher log.", "LoadLibraryW returned null in the client");
                }
                finally { CloseHandle(thread); }
            }
            finally
            {
                if (free)
                    VirtualFreeEx(h, mem, UIntPtr.Zero, MemRelease);
            }
            return Ok;
        }
        finally { CloseHandle(h); }
    }

    private const uint ProcessCreateThread = 0x0002, ProcessVmOperation = 0x0008, ProcessVmRead = 0x0010, ProcessVmWrite = 0x0020,
                       ProcessQueryInformation = 0x0400, ProcessQueryLimitedInformation = 0x1000;
    private const uint MemCommit = 0x1000, MemReserve = 0x2000, MemRelease = 0x8000, PageReadWrite = 0x04;
    private const ushort ImageFileMachineAmd64 = 0x8664;
    private const int ErrorAccessDenied = 5;
    private const uint StillActive = 259;

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(IntPtr h);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetProcessTimes(IntPtr h, out long created, out long exited, out long kernel, out long user);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetExitCodeProcess(IntPtr h, out uint code);

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool QueryFullProcessImageNameW(IntPtr h, uint flags, StringBuilder name, ref uint size);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool IsWow64Process2(IntPtr h, out ushort processMachine, out ushort nativeMachine);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr VirtualAllocEx(IntPtr h, IntPtr addr, UIntPtr size, uint type, uint protect);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool VirtualFreeEx(IntPtr h, IntPtr addr, UIntPtr size, uint type);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] data, UIntPtr size, out UIntPtr written);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandleW(string name);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, BestFitMapping = false)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr CreateRemoteThread(IntPtr h, IntPtr attrs, UIntPtr stack, IntPtr start, IntPtr param, uint flags, out uint id);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern uint WaitForSingleObject(IntPtr h, uint ms);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool GetExitCodeThread(IntPtr h, out uint code);
}
