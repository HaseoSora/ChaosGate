using System.Runtime.InteropServices;

namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for texture swaps from the next game start (true), or withdraws the request (false) (API level 10).
    /// ChaosGate turns swaps on while any installed and enabled plugin asks for them, and off again when none does.
    /// The request is kept across sessions; disabling, updating or uninstalling the plugin withdraws it, so ask again in
    /// Initialize. Render thread only (Initialize, Update, Draw, DrawSettings); other threads get false.
    /// Returns true when swaps will be on at the next start.</summary>
    public bool RequestTextureSwap(bool wanted) => PluginManager.RequestTextureSwap(Manifest.InternalName, wanted);
}

// overlay.ini [texswap] keys the framework manages. "auto=1" marks an enabled=1 the framework wrote, so an enabled=1
// set by hand is never cleared. Other keys and sections are left alone.
internal static partial class OverlayIni
{
    public const string Section = "texswap";

    // True when swaps will be on at the next start. Throws IOException when the file cannot be written.
    public static bool SyncTextureSwap(string path, bool wanted, out bool changed)
    {
        changed = false;
        var enabled = GetPrivateProfileIntW(Section, "enabled", 0, path) == 1;
        var auto = GetPrivateProfileIntW(Section, "auto", 0, path) == 1;
        if (wanted)
        {
            if (enabled)
                return true;
            // auto first: an interrupted pair leaves auto=1 alone, which the next sync heals.
            Write(path, "auto", "1");
            Write(path, "enabled", "1");
            changed = true;
            return true;
        }
        if (!auto)
            return enabled;
        if (enabled)
            Write(path, "enabled", null);
        Write(path, "auto", null);
        changed = true;
        return false;
    }

    private static void Write(string path, string key, string? value)
    {
        if (!WritePrivateProfileStringW(Section, key, value, path))
            throw new IOException($"{Path.GetFileName(path)} could not be written (error {Marshal.GetLastPInvokeError()})");
    }

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint GetPrivateProfileIntW(string section, string key, int fallback, string path);

    [LibraryImport("kernel32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool WritePrivateProfileStringW(string section, string key, string? value, string path);
}
