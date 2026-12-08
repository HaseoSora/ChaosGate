using System.Runtime.InteropServices;

namespace ChaosGate;

public sealed partial class PluginContext
{
    /// <summary>Asks for texture swaps from the next game start (true), or withdraws the request (false) (API level 10).
    /// ChaosGate turns swaps on while any installed and enabled plugin asks for them, and off again when none does.
    /// The request is kept across sessions; disabling, updating or uninstalling the plugin withdraws it, so ask again in
    /// Initialize. false also withdraws the keys asked for with <see cref="RequestTextureSwap(TextureKey, int)"/>.
    /// Render thread only (Initialize, Update, Draw, DrawSettings); other threads get false.
    /// Returns true when swaps will be on at the next start.</summary>
    public bool RequestTextureSwap(bool wanted) => PluginManager.RequestTextureSwap(Manifest.InternalName, wanted);

    /// <summary>Has the overlay prepare one texture for live changes from the next game start, and asks for swaps (API level 11).
    /// The overlay remembers the texture at its upload. With scale 2..8 it also shows the texture through a k-times HD image
    /// holding the game's own pixels upscaled, so HD art registered later shows at once and sharp; scale 1 prepares it at
    /// its own size; 0 withdraws the key. Unlike <see cref="RequestTextureSwap(bool)"/>, the request stays while the plugin
    /// is installed, also when it is disabled, so enabling it again is instant. Uninstalling withdraws it; ask again in
    /// Initialize, since an update may change it. The key's format must be 0. Render thread only; other threads get false.
    /// Returns true when swaps will be on at the next start.</summary>
    public bool RequestTextureSwap(TextureKey key, int scale) => PluginManager.RequestTextureKey(Manifest.InternalName, key, scale);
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

    [LibraryImport("kernel32.dll", StringMarshalling = StringMarshalling.Utf16)]
    private static partial uint GetPrivateProfileStringW(string section, string key, string fallback, [Out] char[] buffer, uint size, string path);
}
