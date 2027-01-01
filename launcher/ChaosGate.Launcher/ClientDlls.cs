using System.Reflection.PortableExecutable;
using System.Runtime.InteropServices;

namespace ChaosGate.Launcher;

public enum DllFault { Missing, NeedsMissing, Damaged, Failed }

public sealed record DllProblem(string Name, DllFault Fault, int Error)
{
    public override string ToString() => Name + Fault switch
    {
        DllFault.Missing => " is missing",
        DllFault.NeedsMissing => " needs a DLL that is missing",
        DllFault.Damaged => " is damaged",
        _ => $" does not load (error {Error})",
    };
}

/// <summary>Names the DLL that kept the game from starting.</summary>
public static class ClientDlls
{
    public const int DllNotFound = unchecked((int)0xC0000135);
    private const int BadImage = unchecked((int)0xC000007B),
                      EntryNotFound = unchecked((int)0xC0000139), InitFailed = unchecked((int)0xC0000142);

    /// <summary>The game ended before its own code and any plugin ran.</summary>
    public static bool IsLoadFailure(int code) => code is DllNotFound or BadImage or EntryNotFound or InitFailed;

    /// <summary>Loads each DLL in the game's import table and lists the ones that fail.</summary>
    public static List<DllProblem> Check(string client)
    {
        var bad = new List<DllProblem>();
        var dir = Path.GetDirectoryName(client)!;
        // No Windows message box for a damaged DLL.
        SetThreadErrorMode(FailCriticalErrors, out var mode);
        try
        {
            foreach (var name in Imports(client))
            {
                var local = Path.Combine(dir, name);
                var (path, flags) = File.Exists(local) ? (local, SearchOwnFolder | SearchSystem) : (name, SearchSystem);
                if (Load(path, flags) is var error and not 0 && !(path == name && OnPath(name)))
                    bad.Add(new(name, error switch
                    {
                        ModuleNotFound => Load(path, flags | DontResolve) == 0 ? DllFault.NeedsMissing : DllFault.Missing,
                        BadExeFormat => DllFault.Damaged,
                        _ => DllFault.Failed,
                    }, error));
            }
        }
        finally
        {
            SetThreadErrorMode(mode, out _);
        }
        return bad;
    }

    public static List<string> Imports(string exe)
    {
        using var pe = new PEReader(File.OpenRead(exe));
        var names = new List<string>();
        var table = pe.PEHeaders.PEHeader!.ImportTableDirectory;
        if (table.Size == 0)
            return names;
        var rows = pe.GetSectionData(table.RelativeVirtualAddress).GetReader();
        while (rows.RemainingBytes >= 20)
        {
            rows.Offset += 12;
            var at = rows.ReadInt32();
            rows.Offset += 4;
            if (at == 0)
                break;
            var text = pe.GetSectionData(at).GetReader();
            var name = text.ReadUTF8(text.IndexOf(0));
            if (!names.Contains(name, StringComparer.OrdinalIgnoreCase))
                names.Add(name);
        }
        return names;
    }

    /// <summary>What the player reads: the DLL and what helps on this system.</summary>
    public static string Status(int code, IReadOnlyList<DllProblem> bad, string system, string wine = "")
    {
        var what = bad.Count switch
        {
            0 => code switch
            {
                DllNotFound => "a DLL is missing",
                BadImage => "a DLL is damaged",
                EntryNotFound => "a DLL is too old",
                _ => "a DLL did not load",
            },
            1 => bad[0].ToString(),
            _ => bad[0].Name + (bad.Count == 2 ? $" and {bad[1].Name}" : $", {bad[1].Name} and {bad.Count - 2} more")
                 + (bad.All(b => b.Fault == DllFault.Missing) ? " are missing" : " do not load"),
        };
        var runtime = bad.Count > 0 && bad.All(b => b.Name.StartsWith("vcruntime", StringComparison.OrdinalIgnoreCase)
                                                    || b.Name.StartsWith("msvcp", StringComparison.OrdinalIgnoreCase));
        return $"The game can't start: {what}. " + system switch
        {
            "Darwin" => TooOld(wine) ? $"Wine {wine} is too old. Use a newer CrossOver, or Wine 9 or newer." : "Use a newer CrossOver or Wine version.",
            "" when runtime => "Install the Microsoft Visual C++ runtime (x64).",
            "" => "Check for Windows updates.",
            _ => TooOld(wine) ? $"Wine {wine} is too old. Use Proton 9 or Wine 9, or newer." : "Use a newer Proton or Wine version.",
        };
    }

    /// <summary>Wine before 9 lacks bcryptprimitives.dll, which the game needs.</summary>
    public static bool TooOld(string wine) => int.TryParse(wine.Split('.', '-')[0], out var major) && major < 9;

    // The game also looks there, ChaosGate's own folder and working folder do not count.
    private static bool OnPath(string name) =>
        (Environment.GetEnvironmentVariable("PATH") ?? "").Split(';', StringSplitOptions.RemoveEmptyEntries)
            .Any(d => !Path.GetFullPath(d).TrimEnd('\\').Equals(Environment.SystemDirectory, StringComparison.OrdinalIgnoreCase) && File.Exists(Path.Combine(d, name)));

    private static int Load(string path, uint flags)
    {
        var module = LoadLibraryExW(path, IntPtr.Zero, flags);
        var error = Marshal.GetLastPInvokeError();
        if (module == IntPtr.Zero)
            return error == 0 ? ModuleNotFound : error;
        FreeLibrary(module);
        return 0;
    }

    private const int ModuleNotFound = 126, BadExeFormat = 193;
    private const uint DontResolve = 1, SearchOwnFolder = 0x100, SearchSystem = 0x800, FailCriticalErrors = 1;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string name, IntPtr file, uint flags);

    [DllImport("kernel32.dll")]
    private static extern bool FreeLibrary(IntPtr module);

    [DllImport("kernel32.dll")]
    private static extern bool SetThreadErrorMode(uint mode, out uint old);
}
