using System.Runtime.InteropServices;

namespace ChaosGate;

/// <summary>overlay.ini [overlay] multi_viewport: lets panels be dragged outside the game window.</summary>
internal static partial class OverlayWindows
{
    private static string IniPath => Path.Combine(Host.HomeDir, "overlay.ini");
    private static bool? _outside;

    public static bool Outside
    {
        get => _outside ??= GetPrivateProfileIntW("overlay", "multi_viewport", 0, IniPath) == 1;
        set
        {
            if (!WritePrivateProfileStringW("overlay", "multi_viewport", value ? "1" : "0", IniPath))
                throw new IOException($"overlay.ini could not be written (error {Marshal.GetLastPInvokeError()})");
            _outside = value;
        }
    }

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint GetPrivateProfileIntW(string section, string key, int fallback, string path);

    [LibraryImport("kernel32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool WritePrivateProfileStringW(string section, string key, string? value, string path);
}
