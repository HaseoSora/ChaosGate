using System.Diagnostics;
using System.Security.Cryptography;
using System.Text.Json;
using System.Xml;

namespace ChaosGate.Launcher;

public enum ClientState { Missing, Current, Changed, UpdatePending, Unknown }

// Resolves paths the same way the official launcher does: Data\launcher.json, relative to the install root.
public sealed class GameInstall
{
    public string Root { get; }
    public string DataDir => Under("Data");
    public string OfficialLauncher
    {
        get
        {
            if (Root.Length == 0)
                return "";
            if (_officialLauncher == null || !File.Exists(_officialLauncher))
                _officialLauncher = InstallLocator.OfficialLauncherIn(Root);
            return _officialLauncher ?? Under(InstallLocator.OfficialLauncherName);
        }
    }

    private string? _officialLauncher;
    public string ConfigPath => Path.Combine(DataDir, "launcher.json");
    public string ConnectionPath => Under("Settings", "connection.xml");
    public string SettingsPath => Under("Settings", "Public", "settings.xml");
    public string PendingPath => Under("Data", ".grunty-public", "transaction.json");
    public string LogsDir => Under("Logs", "Public");

    // Empty while no install is chosen, so nothing resolves against the working directory.
    private string Under(params string[] parts) => Root.Length == 0 ? "" : Path.Combine(new[] { Root }.Concat(parts).ToArray());

    public string Client { get; private set; } = "";
    public string IsoDirectory { get; private set; } = "";
    public string Endpoint { get; private set; } = "";
    public string RecordedVersion { get; private set; } = "";
    public string RecordedSha256 { get; private set; } = "";
    public string ClientVersion { get; private set; } = "";
    public string ClientSha256 { get; private set; } = "";
    public string ConnectionEndpoint { get; private set; } = "";
    public string Display { get; private set; } = "";
    public string Backend { get; private set; } = "";
    public ClientState State { get; private set; } = ClientState.Unknown;
    public string? Problem { get; private set; }

    public GameInstall(string root) => Root = string.IsNullOrWhiteSpace(root) ? "" : Path.GetFullPath(root);

    public bool HasOfficialLauncher => Root.Length > 0 && File.Exists(OfficialLauncher);

    public bool BackendSupportsOverlay => IsAuto || Backend.Equals("vulkan", StringComparison.OrdinalIgnoreCase) || IsDx12;

    // The game then takes Vulkan when it has a usable device, else DX12.
    public bool IsAuto => Backend.Length == 0 || Backend.Equals("auto", StringComparison.OrdinalIgnoreCase);

    // The names the game's settings use.
    public string BackendName => Backend.ToLowerInvariant() switch
    {
        "" or "auto" => "Automatic",
        "dx12" => "DirectX 12",
        "vulkan" => "Vulkan",
        "opengl" => "OpenGL",
        _ => Backend,
    };

    // DX12 has no layer mechanism: the overlay is loaded into the running client instead (test mode).
    public bool IsDx12 => Backend.Equals("dx12", StringComparison.OrdinalIgnoreCase);

    // With server discovery the official code picks the arguments; the client must still be the recorded one.
    public bool CanLaunchWith(OfficialLaunch? official) =>
        official == null ? CanLaunchDirect
        : string.Equals(Path.GetFullPath(official.Client), Client, StringComparison.OrdinalIgnoreCase)
          && (State == ClientState.Current
              || State == ClientState.Changed && official.Sha256.Length > 0 && official.Sha256.Equals(ClientSha256, StringComparison.OrdinalIgnoreCase));

    public bool CanLaunchDirect =>
        State == ClientState.Current && Endpoint.Length > 0
        && string.Equals(Endpoint, ConnectionEndpoint, StringComparison.OrdinalIgnoreCase);

    /// <summary>Reads the install into a new instance; slow (hashes the client), so call it off the UI thread.</summary>
    public static GameInstall Load(string root)
    {
        var install = new GameInstall(root);
        install.Read();
        return install;
    }

    private void Read()
    {
        if (Root.Length == 0)
        {
            Problem = "Choose your game folder in Settings.";
            State = ClientState.Missing;
            return;
        }
        try
        {
            if (!File.Exists(ConfigPath))
            {
                Problem = "Data\\launcher.json not found. Run the official launcher once.";
                State = ClientState.Missing;
                return;
            }

            using (var doc = JsonDocument.Parse(File.ReadAllText(ConfigPath)))
            {
                var r = doc.RootElement;
                Client = Resolve(Str(r, "public_client"));
                var iso = Str(r, "iso_directory");
                IsoDirectory = Resolve(iso.Length == 0 ? "Iso" : iso);
                Endpoint = Str(r, "public_endpoint");
                Display = Str(r, "display");
                RecordedVersion = Str(r, "public_version");
                RecordedSha256 = Str(r, "public_sha256");
            }

            ConnectionEndpoint = ReadXmlText(ConnectionPath, "/connection/public/server_address");
            Backend = ReadBackend(SettingsPath);

            if (Client.Length == 0 || !File.Exists(Client))
            {
                State = ClientState.Missing;
                Problem = "Game client not found.";
                return;
            }

            // The paths above follow the packaged layout: the client sits directly in Data.
            if (!IsPackaged(Client))
            {
                State = ClientState.Unknown;
                Problem = "This install uses the old folder layout, which ChaosGate can't start. Use the official launcher.";
                return;
            }

            ClientVersion = FileVersionInfo.GetVersionInfo(Client).FileVersion ?? "";
            ClientSha256 = Sha256(Client);

            if (File.Exists(PendingPath))
                State = ClientState.UpdatePending;
            else if (RecordedSha256.Length > 0 && ClientSha256.Equals(RecordedSha256, StringComparison.OrdinalIgnoreCase))
                State = ClientState.Current;
            else
                State = ClientState.Changed;
        }
        catch (Exception ex)
        {
            Problem = ex.Message;
        }
    }

    private bool IsPackaged(string client) =>
        string.Equals(Path.GetDirectoryName(client), DataDir, StringComparison.OrdinalIgnoreCase)
        && Path.GetExtension(client).Equals(".exe", StringComparison.OrdinalIgnoreCase)
        && !Path.GetFileName(client).Equals("hpatchz.exe", StringComparison.OrdinalIgnoreCase);

    private string Resolve(string path) =>
        path.Length == 0 ? "" : Path.GetFullPath(Path.Combine(Root, path));

    private static string Str(JsonElement e, string name) =>
        e.TryGetProperty(name, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    // The game's settings only name the renderer here; an unreadable file counts as Auto.
    private static string ReadBackend(string path)
    {
        try
        {
            return ReadXmlText(path, "/settings/backend");
        }
        catch (Exception ex) when (ex is XmlException or IOException or UnauthorizedAccessException)
        {
            Program.Log("settings.xml could not be read, renderer taken as Auto: " + ex.GetType().Name);
            return "";
        }
    }

    private static string ReadXmlText(string path, string xpath)
    {
        if (!File.Exists(path))
            return "";
        var doc = new XmlDocument { XmlResolver = null };
        doc.Load(path);
        return doc.SelectSingleNode(xpath)?.InnerText.Trim() ?? "";
    }

    // Hashed again only when the file's size or times change; a patch rewrites the file.
    private static readonly Dictionary<string, (long Length, DateTime Written, DateTime Created, string Hash)> HashCache = new(StringComparer.OrdinalIgnoreCase);

    private static string Sha256(string path)
    {
        var info = new FileInfo(path);
        var key = (info.Length, info.LastWriteTimeUtc, info.CreationTimeUtc);
        lock (HashCache)
            if (HashCache.TryGetValue(info.FullName, out var c) && (c.Length, c.Written, c.Created) == key)
                return c.Hash;
        string hash;
        using (var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete))
            hash = Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
        info.Refresh();
        if ((info.Length, info.LastWriteTimeUtc, info.CreationTimeUtc) == key)
            lock (HashCache)
                HashCache[info.FullName] = (key.Length, key.LastWriteTimeUtc, key.CreationTimeUtc, hash);
        return hash;
    }
}
