using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using ChaosGate;

// chaosgate-sign: key management and signed plugin releases. The private key never leaves the key file in clear.
return Cli.Run(args);

internal static class Cli
{
    private const string Usage = """
        chaosgate-sign keygen [--key <file>] [--keys-file <OfficialKeys.cs>] [--track updates]
        chaosgate-sign pubkey [--key <file>]
        chaosgate-sign pack --dir <plugin folder> --out <release folder> --url <download base> --manifest <list> [--track testing --stable <published pluginmaster.json>] [--testing <published pluginmaster-testing.json>] [--key <file>]
        chaosgate-sign pack-update --dir <plugin folder> --out <release folder> --url <download base> --manifest <pluginmaster-updates.json> --main <published pluginmaster.json> [--key <file>]
        chaosgate-sign updates-key [--key <file>]
        chaosgate-sign promote --manifest <pluginmaster.json> --from <published pluginmaster-testing.json or pluginmaster-updates.json> --name <plugin> --version <v> [--key <file>]
        chaosgate-sign seal --manifest <list> [--track testing] [--key <file>]
        chaosgate-sign revoke --manifest <list> --name <plugin> --upto <version|all> --reason <text> [--track testing --stable <published pluginmaster.json> [--force yes]] [--key <file>]
        chaosgate-sign unrevoke --manifest <list> --name <plugin> [--track testing] [--key <file>]
        chaosgate-sign verify --manifest <list> [--zips <release folder>]
        chaosgate-sign app-pack --dir <package folder> --out <release folder> --url <download base> --notes-file <file> [--min-version <v>] [--safety-from <published chaosgate-release.json>] [--channel beta] [--stable-from <published chaosgate-release.json>] [--beta-from <published beta chaosgate-release.json>] [--key <file>]
        chaosgate-sign app-verify --manifest <chaosgate-release.json> [--zip <package zip>]
        chaosgate-sign overlay-off --manifest <chaosgate-release.json> --client <version|exe sha256> --reason <text> [--key <file>]
        chaosgate-sign overlay-on --manifest <chaosgate-release.json> --client <version|exe sha256> [--key <file>]
        chaosgate-sign backup --out <file> [--key <file>]
        chaosgate-sign restore --in <file> [--key <file>]
        """;

    public static int Run(string[] args)
    {
        if (args.Length == 0)
        {
            Console.Error.WriteLine(Usage);
            return 2;
        }
        var opt = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        if (args.Length % 2 == 0)
        {
            Console.Error.WriteLine("every option needs a value");
            return 2;
        }
        for (var i = 1; i + 1 < args.Length; i += 2)
        {
            if (!args[i].StartsWith("--", StringComparison.Ordinal))
            {
                Console.Error.WriteLine("unexpected argument: " + args[i]);
                return 2;
            }
            opt[args[i][2..]] = args[i + 1];
        }
        var updates = args[0] is "pack-update" or "updates-key" || args[0] == "keygen" && opt.GetValueOrDefault("track") == SignedLists.Updates;
        var keyFile = opt.GetValueOrDefault("key") ?? (updates ? KeyStore.UpdatesPath : KeyStore.DefaultPath);
        try
        {
            switch (args[0])
            {
                case "keygen":
                    return Keygen(keyFile, opt.GetValueOrDefault("keys-file"), updates);
                case "pack-update":
                    return PackUpdate(Need(opt, "dir"), Need(opt, "out"), Need(opt, "url"), Need(opt, "manifest"), Need(opt, "main"), keyFile);
                case "updates-key":
                    Console.Out.Write(Convert.ToBase64String(UpdatesSeed(keyFile)));
                    return 0;
                case "pubkey":
                    var pub = Ed25519.PublicKey(KeyStore.Load(keyFile));
                    Console.WriteLine($"{Convert.ToBase64String(pub)}  key id {PluginSignature.KeyId(pub)}");
                    return 0;
                case "pack":
                    return Pack(Need(opt, "dir"), Need(opt, "out"), Need(opt, "url"), Need(opt, "manifest"), Track(opt), opt.GetValueOrDefault("stable"),
                        opt.GetValueOrDefault("testing"), keyFile);
                case "promote":
                    return Promote(Need(opt, "manifest"), Need(opt, "from"), Need(opt, "name"), Need(opt, "version"), keyFile);
                case "seal":
                    return EditList(Need(opt, "manifest"), keyFile, Track(opt), _ => { });
                case "revoke":
                    if (Track(opt))
                        ReleaseTool.RequireTestingScope(CheckedList(Need(opt, "stable"), testing: false), Need(opt, "name"), Need(opt, "upto"), Force(opt));
                    return EditList(Need(opt, "manifest"), keyFile, Track(opt), repo =>
                    {
                        foreach (var d in ReleaseTool.Revoke(repo, Need(opt, "name"), Need(opt, "upto"), Need(opt, "reason")))
                            Console.WriteLine($"dropped {d.InternalName} {d.Version} from the list");
                    });
                case "unrevoke":
                    return EditList(Need(opt, "manifest"), keyFile, Track(opt), repo =>
                    {
                        if (ReleaseTool.Unrevoke(repo, Need(opt, "name")) == 0)
                            throw new InvalidOperationException(Need(opt, "name") + " is not revoked in this list");
                    });
                case "verify":
                    return Verify(Need(opt, "manifest"), opt.GetValueOrDefault("zips"));
                case "app-pack":
                    return AppPack(Need(opt, "dir"), Need(opt, "out"), Need(opt, "url"), Need(opt, "notes-file"), opt.GetValueOrDefault("min-version") ?? "",
                        opt.GetValueOrDefault("safety-from"), Channel(opt), opt.GetValueOrDefault("stable-from"), opt.GetValueOrDefault("beta-from"), keyFile);
                case "overlay-off":
                case "overlay-on":
                    return OverlaySwitch(Need(opt, "manifest"), Need(opt, "client"), args[0] == "overlay-off", args[0] == "overlay-off" ? Need(opt, "reason") : "", keyFile);
                case "app-verify":
                    return AppVerify(Need(opt, "manifest"), opt.GetValueOrDefault("zip"));
                case "backup":
                    KeyStore.Backup(keyFile, Need(opt, "out"));
                    Console.WriteLine("Backup written. Keep it and its passphrase apart, off this PC.");
                    return 0;
                case "restore":
                    KeyStore.Restore(Need(opt, "in"), keyFile);
                    Console.WriteLine("Key restored to " + keyFile);
                    return 0;
                default:
                    Console.Error.WriteLine(Usage);
                    return 2;
            }
        }
        catch (Exception ex) when (ex is IOException or InvalidOperationException or CryptographicException or UnauthorizedAccessException or System.Text.Json.JsonException or ArgumentException)
        {
            Console.Error.WriteLine("error: " + ex.Message);
            return 1;
        }
    }

    private static string Need(Dictionary<string, string> opt, string name) =>
        opt.TryGetValue(name, out var v) ? v : throw new ArgumentException($"--{name} is required");

    private static bool Track(Dictionary<string, string> opt) =>
        opt.GetValueOrDefault("track") switch
        {
            null => false,
            SignedLists.Testing => true,
            var t => throw new ArgumentException($"--track must be {SignedLists.Testing}, not '{t}'"),
        };

    private static bool Force(Dictionary<string, string> opt) =>
        opt.GetValueOrDefault("force") switch
        {
            null => false,
            "yes" => true,
            var f => throw new ArgumentException($"--force must be yes, not '{f}'"),
        };

    private static string? Channel(Dictionary<string, string> opt) =>
        opt.GetValueOrDefault("channel") switch
        {
            null => null,
            AppReleases.Beta => AppReleases.Beta,
            var c => throw new ArgumentException($"--channel must be {AppReleases.Beta}, not '{c}'"),
        };

    private static int Keygen(string keyFile, string? keysFile, bool updates)
    {
        if (File.Exists(keyFile))
            throw new InvalidOperationException($"{keyFile} already exists. Delete it yourself first if you really want a new key.");
        var seed = RandomNumberGenerator.GetBytes(32);
        byte[] pub;
        try
        {
            pub = Ed25519.PublicKey(seed);
            KeyStore.Save(keyFile, seed);
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
        var pubText = Convert.ToBase64String(pub);
        File.WriteAllText(Path.Combine(Path.GetDirectoryName(keyFile)!, updates ? "updates-public-key.txt" : "public-key.txt"), pubText + "\n");
        Console.WriteLine("Private key: " + keyFile + " (DPAPI, this Windows user only)");
        Console.WriteLine($"Public key:  {pubText}  key id {PluginSignature.KeyId(pub)}");
        if (keysFile != null)
            Console.WriteLine(ReleaseTool.AddKey(keysFile, pubText, updates ? "Updates" : "Ed25519") ? "Added to " + keysFile : "Already in " + keysFile);
        else
            Console.WriteLine("Add the public key to framework/ChaosGate.Framework/OfficialKeys.cs.");
        Console.WriteLine("Make a backup now: chaosgate-sign backup --out <file on a USB stick>");
        return 0;
    }

    private static int Pack(string dir, string outDir, string url, string manifest, bool testing, string? stableList, string? testingList, string keyFile)
    {
        if (!testing && stableList != null)
            throw new ArgumentException("--stable goes with --track testing");
        if (testing && testingList != null)
            throw new ArgumentException("--testing goes with a main-list pack");
        var seed = KeyStore.Load(keyFile);
        try
        {
            var pub = Convert.ToBase64String(Ed25519.PublicKey(seed));
            if (!OfficialKeys.Ed25519.Contains(pub))
                throw new InvalidOperationException("this key is not in OfficialKeys.cs, so ChaosGate would refuse its signatures. Add it and rebuild.");
            var entry = ReleaseTool.Pack(dir, outDir, url);
            entry.Track = testing ? SignedLists.Testing : null;
            PluginSignature.Sign(entry, seed);
            if (PluginSignature.Check(entry, OfficialKeys.Ed25519) is { } bad)
                throw new InvalidOperationException("the new signature does not verify: " + bad);
            var repo = ReleaseTool.LoadRepo(manifest);
            if (repo.List != null && SignedLists.IsTesting(repo.List) != testing)
                throw new InvalidOperationException(testing ? manifest + " is the main list, not the testing list" : manifest + " is the testing list; pass --track testing");
            if (testingList != null)
                ReleaseTool.RequireNotRevoked(CheckedList(testingList, testing: true), entry, "the testing list");
            if (SignedLists.RevokedBy(repo.List, entry.InternalName, entry.Version) != null)
                throw new InvalidOperationException($"{entry.InternalName} {entry.Version} is revoked in this list; release a higher version");
            PluginRepo? stable = null;
            if (stableList != null)
            {
                stable = CheckedList(stableList, testing: false);
                if (SignedLists.RevokedBy(stable?.List, entry.InternalName, entry.Version) != null)
                    throw new InvalidOperationException($"{entry.InternalName} {entry.Version} is revoked in the main list; release a higher version");
                if (stable != null)
                    ReleaseTool.RequireAboveStable(stable, entry);
            }
            ReleaseTool.Merge(repo, entry);
            if (stable != null)
                foreach (var d in ReleaseTool.PruneBelowStable(repo, stable))
                    Console.WriteLine($"dropped {d.InternalName} {d.Version} from the testing list (the main list has it or a higher version)");
            ReleaseTool.SaveRepo(repo, manifest);
            Console.WriteLine($"{entry.InternalName} {entry.Version}: {Path.GetFileName(new Uri(entry.DownloadUrl).AbsolutePath)} {entry.Size} bytes sha256 {entry.Sha256}");
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    // An owner's update of a plugin the main list has. Needs only the updates key, which signs nothing else.
    private static int PackUpdate(string dir, string outDir, string url, string manifest, string mainList, string keyFile)
    {
        var main = CheckedList(mainList, testing: false) ?? throw new InvalidOperationException(mainList + " does not exist");
        var seed = UpdatesSeed(keyFile);
        try
        {
            var repo = ReleaseTool.LoadRepo(manifest);
            if (File.Exists(manifest) && SignedLists.CheckList(repo, OfficialKeys.Updates, SignedLists.Updates) is { } listBad)
                throw new InvalidOperationException($"{manifest}: {listBad}");
            var entry = ReleaseTool.Pack(dir, outDir, url);
            ReleaseTool.MergeUpdate(repo, main, entry, seed);
            if (PluginSignature.Check(entry, OfficialKeys.Updates) is { } bad)
                throw new InvalidOperationException("the new signature does not verify: " + bad);
            if (SignedLists.CheckList(repo, OfficialKeys.Updates, SignedLists.Updates) is { } sealBad)
                throw new InvalidOperationException("the list does not verify after signing: " + sealBad);
            ReleaseTool.SaveRepo(repo, manifest);
            Console.WriteLine($"{entry.InternalName} {entry.Version}: {entry.Size} bytes sha256 {entry.Sha256}, updates list serial {repo.List!.Serial}");
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    // From CHAOSGATE_UPDATES_KEY on GitHub, else from the key file.
    private static byte[] UpdatesSeed(string keyFile)
    {
        var text = Environment.GetEnvironmentVariable("CHAOSGATE_UPDATES_KEY");
        byte[] seed;
        try { seed = string.IsNullOrWhiteSpace(text) ? KeyStore.Load(keyFile) : Convert.FromBase64String(text.Trim()); }
        catch (FormatException) { throw new InvalidOperationException("CHAOSGATE_UPDATES_KEY is not valid base64"); }
        if (seed.Length != 32 || !OfficialKeys.Updates.Contains(Convert.ToBase64String(Ed25519.PublicKey(seed))))
        {
            CryptographicOperations.ZeroMemory(seed);
            throw new InvalidOperationException("this is not the updates key in OfficialKeys.cs");
        }
        return seed;
    }

    // A published list given to the tool: null when the file is absent (nothing published yet), else it must verify.
    private static PluginRepo? CheckedList(string path, bool testing)
    {
        if (!File.Exists(path))
            return null;
        var repo = ReleaseTool.LoadRepo(path);
        if (repo.List == null && !testing)
        {
            if (repo.Plugins.FirstOrDefault(p => PluginSignature.Check(p, OfficialKeys.Ed25519) != null) is { } bad)
                throw new InvalidOperationException($"{path}: {bad.InternalName} {bad.Version} does not verify");
            return repo;
        }
        if (SignedLists.CheckList(repo, OfficialKeys.Ed25519, testing ? SignedLists.Testing : null) is { } listBad)
            throw new InvalidOperationException($"{path}: {listBad}");
        return repo;
    }

    private static int Promote(string manifest, string from, string name, string version, string keyFile)
    {
        if (!File.Exists(from))
            throw new InvalidOperationException(from + " does not exist");
        var testing = ReleaseTool.LoadRepo(from);
        var track = testing.List?.Track;
        if (track == null)
            throw new InvalidOperationException(from + " is not a testing or updates list");
        if (SignedLists.CheckList(testing, OfficialKeys.For(track), track) is { } listBad)
            throw new InvalidOperationException($"{from}: {listBad}");
        if (testing.Plugins.FirstOrDefault(p => p.InternalName.Equals(name, StringComparison.OrdinalIgnoreCase) && p.Version == version) is { } t
            && (PluginSignature.Check(t, OfficialKeys.For(track)) ?? (PluginSignature.PluginUrl(t.DownloadUrl) ? null : "download address is not allowed")) is { } bad)
            throw new InvalidOperationException($"{name} {version} in the {track} list: {bad}");
        var repo = ReleaseTool.LoadRepo(manifest);
        if (repo.List?.Track != null)
            throw new InvalidOperationException(manifest + " is not the main list; promote writes into the main list");
        var seed = OfficialSeed(keyFile);
        SignedPlugin entry;
        try
        {
            entry = ReleaseTool.Promote(repo, testing, name, version, seed);
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
        if (PluginSignature.Check(entry, OfficialKeys.Ed25519) is { } sigBad)
            throw new InvalidOperationException("the new signature does not verify: " + sigBad);
        ReleaseTool.SaveRepo(repo, manifest);
        Console.WriteLine($"{entry.InternalName} {entry.Version}: promoted from {track} ({Path.GetFileName(new Uri(entry.DownloadUrl).AbsolutePath)}, already uploaded)");
        return 0;
    }

    private static byte[] OfficialSeed(string keyFile)
    {
        if (OfficialKeys.Ed25519.Length == 0)
            throw new InvalidOperationException("OfficialKeys.cs has no key. Run keygen first.");
        var seed = KeyStore.Load(keyFile);
        if (!OfficialKeys.Ed25519.Contains(Convert.ToBase64String(Ed25519.PublicKey(seed))))
        {
            CryptographicOperations.ZeroMemory(seed);
            throw new InvalidOperationException("this key is not in OfficialKeys.cs, so ChaosGate would refuse its signatures. Add it and rebuild.");
        }
        return seed;
    }

    // Loads the list, applies the change, then bumps the serial and signs the header over every entry.
    private static int EditList(string manifest, string keyFile, bool testing, Action<PluginRepo> change)
    {
        var seed = OfficialSeed(keyFile);
        try
        {
            var repo = ReleaseTool.LoadRepo(manifest);
            if (repo.List != null && SignedLists.IsTesting(repo.List) != testing)
                throw new InvalidOperationException(testing ? "this is the main plugin list, not the testing list" : "this is the testing plugin list; pass --track testing");
            change(repo);
            ReleaseTool.Seal(repo, seed, testing);
            if (SignedLists.CheckList(repo, OfficialKeys.Ed25519) is { } bad)
                throw new InvalidOperationException("the list does not verify after signing: " + bad);
            ReleaseTool.SaveRepo(repo, manifest);
            Console.WriteLine($"{(testing ? "testing" : "plugin")} list serial {repo.List!.Serial}, {repo.Plugins.Count} plugin(s), {repo.List.Revoked.Count} revocation(s)");
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    private static int OverlaySwitch(string manifest, string client, bool off, string reason, string keyFile)
    {
        var seed = OfficialSeed(keyFile);
        try
        {
            var r = AppReleases.Parse(File.ReadAllBytes(manifest));
            if (AppReleases.Check(r, OfficialKeys.Ed25519) is { } appBad)
                throw new InvalidOperationException("the release file does not verify: " + appBad);
            AppReleaseTool.PublishedSafety(manifest, OfficialKeys.Ed25519);
            if (!AppReleaseTool.SetOverlayOff(r, client, off, reason))
                throw new InvalidOperationException(off ? "nothing changed" : SignedLists.NormalizeClient(client) + " is not in the kill list");
            AppReleaseTool.SealSafety(r.Safety!, seed);
            File.WriteAllText(manifest + ".tmp", AppReleases.Serialize(r));
            File.Move(manifest + ".tmp", manifest, overwrite: true);
            Console.WriteLine($"overlay kill list serial {r.Safety!.Serial}: " + (r.Safety.OverlayOffForClients.Count == 0 ? "empty" : string.Join(", ", r.Safety.OverlayOffForClients.Select(b => b.Client))));
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    private static int AppPack(string dir, string outDir, string url, string notesFile, string minVersion, string? safetyFrom, string? channel,
        string? stableFrom, string? betaFrom, string keyFile)
    {
        if (channel != null && safetyFrom != null)
            throw new ArgumentException("the overlay kill list is read from the main release only; leave out --safety-from for a test version");
        if (OfficialKeys.Ed25519.Length == 0)
            throw new InvalidOperationException("OfficialKeys.cs has no key, so no ChaosGate could check this release. Run keygen first.");
        var seed = KeyStore.Load(keyFile);
        try
        {
            var pub = Convert.ToBase64String(Ed25519.PublicKey(seed));
            if (!OfficialKeys.Ed25519.Contains(pub))
                throw new InvalidOperationException("this key is not in OfficialKeys.cs, so ChaosGate would refuse its signatures. Add it and rebuild.");
            var release = AppReleaseTool.Pack(dir, outDir, url, File.ReadAllText(notesFile).Trim(), minVersion, channel);
            AppReleaseTool.RequireAbove(release, stableFrom, null, OfficialKeys.Ed25519);
            AppReleaseTool.RequireAbove(release, betaFrom, AppReleases.Beta, OfficialKeys.Ed25519);
            AppReleaseTool.CarryNotes(release, stableFrom ?? safetyFrom, OfficialKeys.Ed25519);
            release.Safety = AppReleaseTool.PublishedSafety(safetyFrom, OfficialKeys.Ed25519);
            AppReleases.Sign(release, seed);
            if (AppReleases.Check(release, OfficialKeys.Ed25519) is { } bad)
                throw new InvalidOperationException("the new signature does not verify: " + bad);
            var manifest = Path.Combine(outDir, AppReleases.ManifestName);
            File.WriteAllText(manifest + ".tmp", AppReleases.Serialize(release));
            File.Move(manifest + ".tmp", manifest, overwrite: true);
            Console.WriteLine($"ChaosGate {release.Version}{(release.Channel != null ? " (" + release.Channel + ")" : "")}: {Path.GetFileName(new Uri(release.DownloadUrl).AbsolutePath)} {release.Size} bytes sha256 {release.Sha256}, {release.Files.Count} files");
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    private static int AppVerify(string manifest, string? zip)
    {
        var problems = AppReleaseTool.Verify(manifest, OfficialKeys.Ed25519, zip);
        foreach (var p in problems)
            Console.Error.WriteLine("FAIL " + p);
        if (problems.Count == 0)
            Console.WriteLine("OK release verified");
        return problems.Count == 0 ? 0 : 1;
    }

    private static int Verify(string manifest, string? zips)
    {
        var repo = ReleaseTool.LoadRepo(manifest);
        var problems = ReleaseTool.Verify(repo, OfficialKeys.For(repo.List?.Track), zips);
        foreach (var p in problems)
            Console.Error.WriteLine("FAIL " + p);
        if (problems.Count == 0)
            Console.WriteLine($"OK {(SignedLists.IsTesting(repo.List) ? "testing list" : "list")} serial {repo.List?.Serial}, {repo.Plugins.Count} plugin(s) verified");
        return problems.Count == 0 ? 0 : 1;
    }
}

internal static partial class KeyStore
{
    private const string Header = "chaosgate-ed25519-dpapi-1";
    private const string BackupHeader = "chaosgate-ed25519-backup-1";
    private static readonly byte[] Entropy = Encoding.UTF8.GetBytes("ChaosGate plugin signing key");

    public static string DefaultPath =>
        Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".chaosgate-signing", "signing-key.dpapi");

    public static string UpdatesPath => Path.Combine(Path.GetDirectoryName(DefaultPath)!, "updates-key.dpapi");

    public static void Save(string path, byte[] seed)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(path))!);
        var blob = Protect(seed);
        using var f = new FileStream(path, FileMode.CreateNew, FileAccess.Write);
        using var w = new StreamWriter(f);
        w.Write(Header + "\n" + Convert.ToBase64String(blob) + "\n");
    }

    public static byte[] Load(string path)
    {
        if (!File.Exists(path))
            throw new InvalidOperationException($"no signing key at {path}. Run keygen first.");
        var lines = File.ReadAllLines(path);
        if (lines.Length < 2 || lines[0] != Header)
            throw new InvalidOperationException(path + " is not a ChaosGate signing key");
        var seed = Unprotect(Convert.FromBase64String(lines[1]));
        if (seed.Length != 32)
            throw new InvalidOperationException(path + " holds a key of the wrong size");
        return seed;
    }

    // Passphrase backup (PBKDF2-SHA256 + AES-GCM), so the key survives a Windows reinstall.
    public static void Backup(string keyFile, string outFile)
    {
        var seed = Load(keyFile);
        try
        {
            var pass = ReadPassphrase("Backup passphrase: ");
            if (pass.Length < 12)
                throw new InvalidOperationException("use a passphrase of at least 12 characters");
            if (ReadPassphrase("Repeat it: ") != pass)
                throw new InvalidOperationException("the passphrases differ");
            var salt = RandomNumberGenerator.GetBytes(16);
            var nonce = RandomNumberGenerator.GetBytes(12);
            var key = Rfc2898DeriveBytes.Pbkdf2(pass, salt, 600_000, HashAlgorithmName.SHA256, 32);
            var cipher = new byte[32];
            var tag = new byte[16];
            using (var gcm = new AesGcm(key, 16))
                gcm.Encrypt(nonce, seed, cipher, tag);
            CryptographicOperations.ZeroMemory(key);
            using var f = new FileStream(outFile, FileMode.CreateNew, FileAccess.Write);
            using var w = new StreamWriter(f);
            w.Write(string.Join("\n", BackupHeader, Convert.ToBase64String(salt), Convert.ToBase64String(nonce),
                Convert.ToBase64String(cipher), Convert.ToBase64String(tag)) + "\n");
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    public static void Restore(string inFile, string keyFile)
    {
        if (File.Exists(keyFile))
            throw new InvalidOperationException($"{keyFile} already exists");
        var lines = File.ReadAllLines(inFile);
        if (lines.Length < 5 || lines[0] != BackupHeader)
            throw new InvalidOperationException(inFile + " is not a ChaosGate key backup");
        var pass = ReadPassphrase("Backup passphrase: ");
        var key = Rfc2898DeriveBytes.Pbkdf2(pass, Convert.FromBase64String(lines[1]), 600_000, HashAlgorithmName.SHA256, 32);
        var seed = new byte[32];
        try
        {
            using (var gcm = new AesGcm(key, 16))
                gcm.Decrypt(Convert.FromBase64String(lines[2]), Convert.FromBase64String(lines[3]), Convert.FromBase64String(lines[4]), seed);
            Save(keyFile, seed);
            Console.WriteLine("Public key: " + Convert.ToBase64String(Ed25519.PublicKey(seed)));
        }
        catch (AuthenticationTagMismatchException)
        {
            throw new InvalidOperationException("wrong passphrase or damaged backup");
        }
        finally
        {
            CryptographicOperations.ZeroMemory(key);
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    private static string ReadPassphrase(string prompt)
    {
        if (Console.IsInputRedirected)
            return Console.ReadLine() ?? "";
        Console.Write(prompt);
        var sb = new StringBuilder();
        while (true)
        {
            var k = Console.ReadKey(intercept: true);
            if (k.Key == ConsoleKey.Enter)
                break;
            if (k.Key == ConsoleKey.Backspace)
            {
                if (sb.Length > 0)
                    sb.Length--;
                continue;
            }
            if (!char.IsControl(k.KeyChar))
                sb.Append(k.KeyChar);
        }
        Console.WriteLine();
        return sb.ToString();
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Blob
    {
        public int Size;
        public nint Data;
    }

    [LibraryImport("crypt32.dll", SetLastError = true, StringMarshalling = StringMarshalling.Utf16)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool CryptProtectData(ref Blob input, string? description, ref Blob entropy, nint reserved, nint prompt, int flags, out Blob output);

    [LibraryImport("crypt32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool CryptUnprotectData(ref Blob input, nint description, ref Blob entropy, nint reserved, nint prompt, int flags, out Blob output);

    [LibraryImport("kernel32.dll")]
    private static partial nint LocalFree(nint mem);

    private const int UiForbidden = 0x1;

    private static byte[] Protect(byte[] data) => Run(data, true);

    private static byte[] Unprotect(byte[] data) => Run(data, false);

    private static unsafe byte[] Run(byte[] data, bool protect)
    {
        fixed (byte* d = data)
        fixed (byte* e = Entropy)
        {
            var input = new Blob { Size = data.Length, Data = (nint)d };
            var entropy = new Blob { Size = Entropy.Length, Data = (nint)e };
            var ok = protect
                ? CryptProtectData(ref input, "ChaosGate signing key", ref entropy, 0, 0, UiForbidden, out var output)
                : CryptUnprotectData(ref input, 0, ref entropy, 0, 0, UiForbidden, out output);
            if (!ok)
                throw new CryptographicException($"DPAPI failed (error {Marshal.GetLastPInvokeError()}); the key file belongs to another Windows user or PC");
            try
            {
                var result = new byte[output.Size];
                Marshal.Copy(output.Data, result, 0, output.Size);
                return result;
            }
            finally
            {
                if (!protect)
                    new Span<byte>((void*)output.Data, output.Size).Clear();
                LocalFree(output.Data);
            }
        }
    }
}
