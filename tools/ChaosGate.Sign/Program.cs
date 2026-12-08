using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using ChaosGate;

// chaosgate-sign: key management and signed plugin releases. The private key never leaves the key file in clear.
return Cli.Run(args);

internal static class Cli
{
    private const string Usage = """
        chaosgate-sign keygen [--key <file>] [--keys-file <OfficialKeys.cs>]
        chaosgate-sign pubkey [--key <file>]
        chaosgate-sign pack --dir <plugin folder> --out <release folder> --url <download base> --manifest <pluginmaster.json> [--key <file>]
        chaosgate-sign verify --manifest <pluginmaster.json> [--zips <release folder>]
        chaosgate-sign app-pack --dir <package folder> --out <release folder> --url <download base> --notes-file <file> [--min-version <v>] [--key <file>]
        chaosgate-sign app-verify --manifest <chaosgate-release.json> [--zip <package zip>]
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
        var keyFile = opt.GetValueOrDefault("key") ?? KeyStore.DefaultPath;
        try
        {
            switch (args[0])
            {
                case "keygen":
                    return Keygen(keyFile, opt.GetValueOrDefault("keys-file"));
                case "pubkey":
                    var pub = Ed25519.PublicKey(KeyStore.Load(keyFile));
                    Console.WriteLine($"{Convert.ToBase64String(pub)}  key id {PluginSignature.KeyId(pub)}");
                    return 0;
                case "pack":
                    return Pack(Need(opt, "dir"), Need(opt, "out"), Need(opt, "url"), Need(opt, "manifest"), keyFile);
                case "verify":
                    return Verify(Need(opt, "manifest"), opt.GetValueOrDefault("zips"));
                case "app-pack":
                    return AppPack(Need(opt, "dir"), Need(opt, "out"), Need(opt, "url"), Need(opt, "notes-file"), opt.GetValueOrDefault("min-version") ?? "", keyFile);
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

    private static int Keygen(string keyFile, string? keysFile)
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
        File.WriteAllText(Path.Combine(Path.GetDirectoryName(keyFile)!, "public-key.txt"), pubText + "\n");
        Console.WriteLine("Private key: " + keyFile + " (DPAPI, this Windows user only)");
        Console.WriteLine($"Public key:  {pubText}  key id {PluginSignature.KeyId(pub)}");
        if (keysFile != null)
            Console.WriteLine(ReleaseTool.AddKey(keysFile, pubText) ? "Added to " + keysFile : "Already in " + keysFile);
        else
            Console.WriteLine("Add the public key to framework/ChaosGate.Framework/OfficialKeys.cs.");
        Console.WriteLine("Make a backup now: chaosgate-sign backup --out <file on a USB stick>");
        return 0;
    }

    private static int Pack(string dir, string outDir, string url, string manifest, string keyFile)
    {
        var seed = KeyStore.Load(keyFile);
        try
        {
            var pub = Convert.ToBase64String(Ed25519.PublicKey(seed));
            if (!OfficialKeys.Ed25519.Contains(pub))
                throw new InvalidOperationException("this key is not in OfficialKeys.cs, so ChaosGate would refuse its signatures. Add it and rebuild.");
            var entry = ReleaseTool.Pack(dir, outDir, url);
            PluginSignature.Sign(entry, seed);
            if (PluginSignature.Check(entry, OfficialKeys.Ed25519) is { } bad)
                throw new InvalidOperationException("the new signature does not verify: " + bad);
            var repo = ReleaseTool.LoadRepo(manifest);
            ReleaseTool.Merge(repo, entry);
            ReleaseTool.SaveRepo(repo, manifest);
            Console.WriteLine($"{entry.InternalName} {entry.Version}: {Path.GetFileName(new Uri(entry.DownloadUrl).AbsolutePath)} {entry.Size} bytes sha256 {entry.Sha256}");
            return 0;
        }
        finally
        {
            CryptographicOperations.ZeroMemory(seed);
        }
    }

    private static int AppPack(string dir, string outDir, string url, string notesFile, string minVersion, string keyFile)
    {
        if (OfficialKeys.Ed25519.Length == 0)
            throw new InvalidOperationException("OfficialKeys.cs has no key, so no ChaosGate could check this release. Run keygen first.");
        var seed = KeyStore.Load(keyFile);
        try
        {
            var pub = Convert.ToBase64String(Ed25519.PublicKey(seed));
            if (!OfficialKeys.Ed25519.Contains(pub))
                throw new InvalidOperationException("this key is not in OfficialKeys.cs, so ChaosGate would refuse its signatures. Add it and rebuild.");
            var release = AppReleaseTool.Pack(dir, outDir, url, File.ReadAllText(notesFile).Trim(), minVersion);
            AppReleases.Sign(release, seed);
            if (AppReleases.Check(release, OfficialKeys.Ed25519) is { } bad)
                throw new InvalidOperationException("the new signature does not verify: " + bad);
            var manifest = Path.Combine(outDir, AppReleases.ManifestName);
            File.WriteAllText(manifest + ".tmp", AppReleases.Serialize(release));
            File.Move(manifest + ".tmp", manifest, overwrite: true);
            Console.WriteLine($"ChaosGate {release.Version}: {Path.GetFileName(new Uri(release.DownloadUrl).AbsolutePath)} {release.Size} bytes sha256 {release.Sha256}, {release.Files.Count} files");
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
        var problems = ReleaseTool.Verify(repo, OfficialKeys.Ed25519, zips);
        foreach (var p in problems)
            Console.Error.WriteLine("FAIL " + p);
        if (problems.Count == 0)
            Console.WriteLine($"OK {repo.Plugins.Count} plugin(s) verified");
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
