using System.Runtime.InteropServices;

namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for texture swaps from the next game start, or withdraws the request and its keys (API level 10).
    /// Disabling, updating or uninstalling withdraws it. Render thread only. True when swaps will be on.</summary>
    public bool RequestTextureSwap(bool wanted) => PluginManager.RequestTextureSwap(Manifest.InternalName, wanted);

    /// <summary>Holds one texture for live changes from the next game start (API level 11). Scale 2..8 adds a k-times HD
    /// image, 1 keeps its size, 0 withdraws. Kept while installed. Key format 0, render thread only.</summary>
    public bool RequestTextureSwap(TextureKey key, int scale) => PluginManager.RequestTextureKey(Manifest.InternalName, key, scale);
}

// overlay.ini [texswap] keys the framework manages. Swaps are on when enabled is missing; only enabled=0 set by hand
// turns them off. "auto=1" marks an enabled=1 the framework wrote. Other keys and sections are left alone.
internal static partial class OverlayIni
{
    public const string Section = "texswap";

    // True when swaps will be on at the next start. Throws IOException when the file cannot be written.
    public static bool SyncTextureSwap(string path, bool wanted, out bool changed)
    {
        changed = false;
        var enabled = GetPrivateProfileIntW(Section, "enabled", 1, path) == 1;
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
        return true;
    }

    // Writes promote=<value>, or removes it for null. The key belongs to ChaosGate.
    public static void SyncPromote(string path, string? value, out bool changed)
    {
        var buffer = new char[2048];
        var n = GetPrivateProfileStringW(Section, "promote", "", buffer, (uint)buffer.Length, path);
        var current = new string(buffer, 0, (int)n);
        changed = (value ?? "") != current;
        if (changed)
            Write(path, "promote", string.IsNullOrEmpty(value) ? null : value);
    }

    // Writes late=1, or removes it. True when the file changed.
    public static bool SyncLate(string path, bool on)
    {
        var current = GetPrivateProfileIntW(Section, "late", 0, path) == 1;
        if (current == on)
            return false;
        Write(path, "late", on ? "1" : null);
        return true;
    }

    private static void Write(string path, string key, string? value) => Write(path, Section, key, value);

    private static void Write(string path, string section, string key, string? value)
    {
        if (!WritePrivateProfileStringW(section, key, value, path))
            throw new IOException($"{Path.GetFileName(path)} could not be written (error {Marshal.GetLastPInvokeError()})");
    }

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint GetPrivateProfileIntW(string section, string key, int fallback, string path);

    [LibraryImport("kernel32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool WritePrivateProfileStringW(string section, string key, string? value, string path);

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint GetPrivateProfileStringW(string section, string key, string fallback, [Out] char[] buffer, uint size, string path);
}
