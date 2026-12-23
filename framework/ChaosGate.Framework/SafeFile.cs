using System.Text.Json;

namespace ChaosGate;

// Settings files with one older copy beside them. After a hard reset the newest write can come back empty; the older copy
// is then used.
internal static class SafeFile
{
    // Windows writes file data to the disk seconds after the rename; only a file older than this is worth keeping.
    private static readonly TimeSpan OnDisk = TimeSpan.FromMinutes(1);

    public static string Backup(string path) => path + ".bak";

    public static void Write(string path, string text)
    {
        var tmp = path + ".tmp";
        File.WriteAllText(tmp, text);
        try
        {
            if (File.Exists(path) && DateTime.UtcNow - File.GetLastWriteTimeUtc(path) > OnDisk)
            {
                File.Replace(tmp, path, Backup(path), ignoreMetadataErrors: true);
                return;
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or PlatformNotSupportedException)
        {
        }
        File.Move(tmp, path, overwrite: true);
    }

    /// <summary>Reads path, or the older copy when path is not valid; path is then kept as .bad and replaced by that copy.
    /// Throws what reading path threw when there is no usable copy.</summary>
    public static T Read<T>(string path)
    {
        try
        {
            return Parse<T>(path);
        }
        catch (JsonException ex) when (File.Exists(Backup(path)))
        {
            T older;
            try { older = Parse<T>(Backup(path)); }
            catch (Exception) { throw ex; }
            if (PluginFiles.KeepBadCopy(path) is not { } bad)
                throw;
            File.Copy(Backup(path), path, overwrite: true);
            Host.Log($"{Path.GetFileName(path)} unreadable, its older copy is used; the unreadable file is kept as {Path.GetFileName(bad)}: {ex.Message}");
            return older;
        }
    }

    private static T Parse<T>(string path) =>
        JsonSerializer.Deserialize<T>(File.ReadAllText(path), Json.Options) ?? throw new JsonException("the file is empty");
}
