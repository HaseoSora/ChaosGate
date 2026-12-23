using System.Runtime.InteropServices;

namespace ChaosGate.Launcher;

// .NET ends the process when icu.dll loads but lacks a function or its data. Proton's icu.dll only forwards to
// icuuc68.dll and icuin68.dll, which some Wine builds do not ship. The data check is the call .NET makes itself.
// Runs before anything uses a culture; .NET reads the switch once.
internal static class WineIcu
{
    private const uint SearchSystem32 = 0x800;

    public static void Apply()
    {
        if (Unusable())
            AppContext.SetSwitch("System.Globalization.UseNls", true);
    }

    private static bool Unusable()
    {
        if (GetProcAddress(GetModuleHandleW("ntdll.dll"), "wine_get_version") == 0)
            return false;
        var icu = LoadLibraryExW("icu.dll", 0, SearchSystem32);
        if (icu == 0)
            return false;
        var dataVersion = GetProcAddress(icu, "ulocdata_getCLDRVersion");
        if (dataVersion == 0 || GetProcAddress(icu, "u_strlen") == 0 || GetProcAddress(icu, "u_charsToUChars") == 0
            || GetProcAddress(icu, "ucol_open") == 0 || GetProcAddress(icu, "udat_open") == 0)
            return true;
        Marshal.GetDelegateForFunctionPointer<DataVersionFn>(dataVersion)(out _, out var error);
        return error > 0;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void DataVersionFn(out uint version, out int error);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern nint GetModuleHandleW(string name);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
    private static extern nint LoadLibraryExW(string name, nint file, uint flags);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, ExactSpelling = true)]
    private static extern nint GetProcAddress(nint module, string name);
}
