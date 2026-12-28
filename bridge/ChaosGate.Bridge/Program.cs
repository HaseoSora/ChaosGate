using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Reflection;
using System.Text;
using System.Windows.Forms;

namespace ChaosGate.Bridge;

// Runs the official patcher's own update, settings and notes code, so ChaosGate never reimplements their protocol.
// Output lines: PROGRESS <pct> <label> | RESULT <key>=<value> | NOTES <base64> | ERROR <message>
// Exit codes: 0 ok, 1 failed, 2 official patcher layout not supported, 3 official patcher update staged.
internal static class Program
{
    internal const int Ok = 0, Failed = 1, Unsupported = 2, PatcherUpdate = 3;

    [STAThread]
    private static int Main(string[] args)
    {
        Console.OutputEncoding = new UTF8Encoding(false);
        if (args.Length == 3 && args[0] == "probe" && (args[1] == "--root" || args[1] == "--exe"))
            return RunProbe(args[1] == "--exe" ? args[2] : Worker.FindOfficial(args[2]) ?? Path.Combine(args[2], Worker.OfficialExes[0]));
        if (args.Length != 3 || args[1] != "--root")
        {
            Console.WriteLine("ERROR usage: ChaosGate.Bridge <check-patcher|update|settings|notes|probe> --root <install> | probe --exe <launcher>");
            return Failed;
        }
        string root = Path.GetFullPath(args[2]);
        if (Worker.FindOfficial(root) == null || !File.Exists(Path.Combine(root, "Data", "launcher.json")))
        {
            Console.WriteLine("ERROR Official launcher not found in " + root);
            return Failed;
        }

        // The official code resolves Data\hpatchz.exe and friends from its AppDomain base directory.
        var setup = new AppDomainSetup { ApplicationBase = root };
        AppDomain domain = AppDomain.CreateDomain("official", null, setup);
        try
        {
            var worker = (Worker)domain.CreateInstanceFromAndUnwrap(typeof(Worker).Assembly.Location, typeof(Worker).FullName);
            return worker.Run(args[0], root);
        }
        catch (Exception ex)
        {
            Console.WriteLine("ERROR " + ex.Message);
            return Failed;
        }
        finally
        {
            try { AppDomain.Unload(domain); }
            catch (CannotUnloadAppDomainException) { }
        }
    }

    private static int RunProbe(string exe)
    {
        exe = Path.GetFullPath(exe);
        if (!File.Exists(exe))
        {
            Console.WriteLine("ERROR Official launcher not found: " + exe);
            return Failed;
        }
        try
        {
            string hash = Worker.Sha256(exe);
            Console.WriteLine("RESULT patcher=" + FileVersionInfo.GetVersionInfo(exe).FileVersion);
            Console.WriteLine("RESULT sha256=" + hash);
            Console.WriteLine("RESULT allowlisted=" + (Array.IndexOf(Worker.Supported, hash) >= 0 ? "1" : "0"));
            return Probe.Run(exe);
        }
        catch (Exception ex)
        {
            Exception inner = ex is TargetInvocationException && ex.InnerException != null ? ex.InnerException : ex;
            Console.WriteLine("ERROR " + inner.GetType().Name + ": " + inner.Message);
            return Failed;
        }
    }
}

public sealed class Worker : MarshalByRefObject
{
    // An install keeps the old launcher name until the official launcher updates itself.
    internal static readonly string[] OfficialExes = { "Epitaph Launcher.exe", "Re-Fragment Launcher.exe" };
    private const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic;

    private Assembly _official;

    public int Run(string verb, string root)
    {
        try
        {
            string exe = FindOfficial(root) ?? throw new FileNotFoundException("Official launcher not found in " + root);
            Out("RESULT patcher=" + FileVersionInfo.GetVersionInfo(exe).FileVersion);
            string hash = Sha256(exe);
            if (Array.IndexOf(Supported, hash) < 0)
            {
                Out("ERROR ChaosGate doesn't support this version of the official launcher yet (sha256 " + hash.Substring(0, 12) + ").");
                return Program.Unsupported;
            }
            // The official launcher comes from a download, so it may carry a zone mark that LoadFrom refuses (0x80131515); its hash is checked above.
            _official = Assembly.UnsafeLoadFrom(exe);
            ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
            SetStatic(T("LauncherConfig"), "FilePath", Path.Combine(root, "Data", "launcher.json"));

            // The launcher leaves this out under Wine.
            if (Environment.GetEnvironmentVariable("CHAOSGATE_RELAY") == "1")
                Relay.Start();
            try { return Ask(verb, exe); }
            catch (Exception ex) when (Relay.Running && !Relay.Unanswered && IsLineFailure(ex)) { }
            // The server answered but the relay did not work here, so the official code connects by itself.
            Relay.Stop();
            return Ask(verb, exe);
        }
        catch (Exception ex)
        {
            if (IsLineFailure(ex))
                Out("RESULT no-answer=1");
            Exception inner = ex;
            while ((inner is TargetInvocationException || inner is TypeInitializationException) && inner.InnerException != null)
                inner = inner.InnerException;
            // Only reflection failures raised here mean an unsupported layout; errors thrown inside official code are failures.
            if (inner == ex && (inner is MissingMemberException || inner is TargetParameterCountException || inner is AmbiguousMatchException
                || inner is InvalidCastException || inner is ArgumentException))
            {
                Out("ERROR ChaosGate doesn't support this version of the official launcher yet (" + inner.Message + ").");
                return Program.Unsupported;
            }
            Out("ERROR " + (string.IsNullOrEmpty(inner.Message) ? inner.GetType().Name : inner.Message));
            return Program.Failed;
        }
        finally
        {
            Relay.Stop();
        }
    }

    private int Ask(string verb, string exe)
    {
        switch (verb)
        {
            case "check-patcher": return CheckPatcher(exe);
            case "update": return Update();
            case "settings": return Settings();
            case "notes": return Notes();
            default:
                Out("ERROR unknown verb " + verb);
                return Program.Failed;
        }
    }

    // The official code drops the cause of "Unable to retrieve patch...".
    private static bool IsLineFailure(Exception ex)
    {
        for (; ex != null; ex = ex.InnerException)
            if (ex is WebException web
                    ? web.Response == null && web.Status != WebExceptionStatus.TrustFailure && web.Status != WebExceptionStatus.SecureChannelFailure
                    : ex is SocketException || ex.Message == "Unable to retrieve patch...")
                return true;
        return false;
    }

    // Official launcher builds whose Launcher.Execute public path this bridge mirrors.
    internal static readonly string[] Supported =
    {
        "d3ed607036df9ef3fc1971e4e2589e41de9e30dbb01d72b8d411aa3a4922a416", // 0.1.10.0
        "bc7e7684b22856102e69582610e8be6611b2ecf9fe578038eeaec421b60c633a", // 0.1.16.0
        "3360cb7b38971e826cefbab870b2893920058060bf345df728830e55c5196d44", // 0.1.20.0
        "b3e8b94a6f5bbb07add36f5f3fffe097edb2a335497d726a8b82191c95d73b8c", // 0.1.21.0
        "3409afde31a41950dde863a703679cf725f5c041b6b1c4000b3ce502345562c0", // 0.1.22.0
    };

    // Same rule as the launcher's InstallLocator; the hash allowlist still decides support.
    internal static string FindOfficial(string root)
    {
        string known = OfficialExes.Select(n => Path.Combine(root, n)).FirstOrDefault(File.Exists);
        if (known != null || !File.Exists(Path.Combine(root, "Data", "launcher.json")))
            return known;
        string[] files;
        try
        {
            files = Directory.GetFiles(root, "*.exe");
        }
        catch (Exception)
        {
            return null;
        }
        foreach (string exe in files)
        {
            if (!string.Equals(Path.GetExtension(exe), ".exe", StringComparison.OrdinalIgnoreCase))
                continue;
            try
            {
                FileVersionInfo v = FileVersionInfo.GetVersionInfo(exe);
                if (IsOfficial(v.ProductName, v.OriginalFilename, v.InternalName))
                    return exe;
            }
            catch (Exception)
            {
            }
        }
        return null;
    }

    private static bool IsOfficial(string product, string originalName, string internalName)
    {
        if (OfficialExes.Any(n => string.Equals(n, originalName, StringComparison.OrdinalIgnoreCase) || string.Equals(n, internalName, StringComparison.OrdinalIgnoreCase)))
            return true;
        string p = product ?? "";
        return p.IndexOf("Launcher", StringComparison.OrdinalIgnoreCase) >= 0
               && (p.IndexOf("Epitaph", StringComparison.OrdinalIgnoreCase) >= 0 || p.IndexOf("Re-Fragment", StringComparison.OrdinalIgnoreCase) >= 0);
    }

    internal static string Sha256(string path)
    {
        using (var sha = System.Security.Cryptography.SHA256.Create())
        using (var f = File.OpenRead(path))
            return BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "").ToLowerInvariant();
    }

    private int CheckPatcher(string exe)
    {
        MethodInfo fetch = Method(T("EmergencyLauncherUpdate"), "Fetch");
        var fetchFn = (Func<string, int, byte[]>)Delegate.CreateDelegate(typeof(Func<string, int, byte[]>), fetch);
        var staged = (string)Static(T("EmergencyLauncherUpdate"), "Stage", exe, fetchFn);
        if (staged == null)
        {
            Out("RESULT patcher-current=1");
            return Program.Ok;
        }
        Out("RESULT patcher-staged=" + staged);
        return Program.PatcherUpdate;
    }

    // Mirrors the official Launcher.Execute public path up to Process.Start, which ChaosGate does itself.
    private int Update()
    {
        Type updates = T("Updates");
        object config = LoadConfig();
        if (updates.GetMethod("BrandClient", BindingFlags.Static | Any) != null)
            return UpdateBranded(updates, config);
        var client = (string)Field(config, "public_client");
        if (!File.Exists(client))
        {
            Out("ERROR Complete Public game package required.");
            return Program.Failed;
        }
        Action<int, string> progress = (pct, label) => Out("PROGRESS " + pct + " " + label);
        object feed = Static(updates, "EnsurePublicCurrent", config, progress);

        var releases = (Array)Field(feed, "releases");
        object latest = releases.GetValue(releases.Length - 1);
        SetField(config, "public_sha256", Static(updates, "Hash", client));
        SetField(config, "public_version", Field(latest, "version"));
        SetField(config, "public_endpoint", Field(feed, "endpoint"));
        SetField(config, "public_split_settings", true);
        Instance(config, "Save");

        // The official launcher holds .grunty around PreparePlay.
        string gate = Path.Combine(Path.GetDirectoryName(client), ".grunty");
        FileStream held;
        try
        {
            held = new FileStream(gate, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        }
        catch (IOException)
        {
            Out("ERROR The official launcher is busy (update or launch in progress).");
            return Program.Failed;
        }
        using (held)
        {
            File.SetAttributes(gate, File.GetAttributes(gate) | FileAttributes.Hidden);
            Static(updates, "PreparePlay", client, false, (string)Field(feed, "endpoint"));
        }
        Out("RESULT version=" + Field(latest, "version"));
        return Program.Ok;
    }

    // 0.1.20+: Launcher.Execute public path. With server discovery the client gets the connection's arguments
    // (--connect, --server-name, --tls-ca), so they are passed back for ChaosGate's own Process.Start.
    private int UpdateBranded(Type updates, object config)
    {
        object deployment = Field(config, "deployment");
        string client = (string)Field(config, "public_client");
        object version = null;
        if (deployment == null || (string)Field(deployment, "GameUpdates") != "")
        {
            Action<int, string> progress = (pct, label) => Out("PROGRESS " + pct + " " + label);
            object feed = Static(updates, "EnsurePublicCurrent", config, progress);
            var releases = (Array)Field(feed, "releases");
            version = Field(releases.GetValue(releases.Length - 1), "version");
            if (deployment == null && (bool)Field(feed, "discover_server"))
            {
                config = LoadConfig();
                client = (string)Field(config, "public_client");
            }
            else
            {
                SetField(config, "public_sha256", Static(updates, "Hash", client));
                SetField(config, "public_version", version);
                SetField(config, "public_endpoint", Field(feed, "endpoint"));
                SetField(config, "public_split_settings", true);
                Instance(config, "Save");
            }
        }
        string endpoint = (string)Field(config, "public_endpoint");

        string gate = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(client)), ".grunty");
        FileStream held;
        try
        {
            held = new FileStream(gate, FileMode.OpenOrCreate, FileAccess.ReadWrite, FileShare.None);
        }
        catch (IOException)
        {
            Out("ERROR The official launcher is busy (update or launch in progress).");
            return Program.Failed;
        }
        string args;
        using (held)
        {
            File.SetAttributes(gate, File.GetAttributes(gate) | FileAttributes.Hidden);
            client = (string)Static(updates, "BrandClient", client);
            var psi = (ProcessStartInfo)Static(updates, "PreparePlay", client, false, endpoint);
            args = psi.Arguments ?? "";
            if (endpoint != null && Static(T("Deployment"), "Read") == null)
                args = "--connect " + (string)Static(updates, "Quote", endpoint);
        }
        // The discovery branch does not record the client hash, so ChaosGate checks the client against this one.
        Out("RESULT client=" + client);
        Out("RESULT sha256=" + (string)Static(updates, "Hash", client));
        Out("RESULT args=" + args);
        if (version != null)
            Out("RESULT version=" + version);
        return Program.Ok;
    }

    private int Settings()
    {
        object config = LoadConfig();
        Type store = T("SettingsStore");
        SetStatic(store, "Client", (string)Field(config, "public_client"));
        if ((bool)Static(store, "Running"))
        {
            Out("ERROR Close the game before changing its settings.");
            return Program.Failed;
        }
        // A server deployment also reads the split settings.
        FieldInfo deployment = config.GetType().GetField("deployment", BindingFlags.Instance | Any);
        object model = (bool)Field(config, "public_split_settings") || deployment?.GetValue(config) != null
            ? Static(store, "Read")
            : Static(store, "ReadPublic", (string)Field(config, "public_endpoint"));

        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        using (var dialog = (Form)Activator.CreateInstance(T("SettingsDialog"), BindingFlags.Instance | Any, null,
                   new[] { model, config }, null))
        {
            dialog.StartPosition = FormStartPosition.CenterScreen;
            dialog.TopMost = true;
            DialogResult r = dialog.ShowDialog();
            Out("RESULT saved=" + (r == DialogResult.OK ? "1" : "0"));
        }
        return Program.Ok;
    }

    private int Notes()
    {
        var text = (string)Static(T("Updates"), "PublicNotes");
        Out("NOTES " + Convert.ToBase64String(Encoding.UTF8.GetBytes(text ?? "")));
        return Program.Ok;
    }

    private Type T(string name) =>
        _official.GetType("Launcher." + name) ?? _official.GetType("ReFragmentedLauncher." + name)
        ?? throw new MissingMemberException("type " + name);

    // The official launcher loads through LoadBound when it has one; it pins the public patch URL.
    private object LoadConfig()
    {
        Type config = T("LauncherConfig");
        return config.GetMethods(BindingFlags.Static | Any).Any(m => m.Name == "LoadBound")
            ? Static(config, "LoadBound")
            : Static(config, "Load");
    }

    private static MethodInfo Method(Type t, string name) =>
        t.GetMethod(name, BindingFlags.Static | Any) ?? throw new MissingMemberException(t.Name + "." + name);

    private static object Static(Type t, string name, params object[] args) => Method(t, name).Invoke(null, args);

    private static object Instance(object o, string name, params object[] args) =>
        (o.GetType().GetMethod(name, BindingFlags.Instance | Any) ?? throw new MissingMemberException(o.GetType().Name + "." + name))
        .Invoke(o, args);

    private static FieldInfo FieldInfoOf(Type t, string name, BindingFlags kind) =>
        t.GetField(name, kind | Any) ?? throw new MissingMemberException(t.Name + "." + name);

    private static object Field(object o, string name) => FieldInfoOf(o.GetType(), name, BindingFlags.Instance).GetValue(o);

    private static void SetField(object o, string name, object value) =>
        FieldInfoOf(o.GetType(), name, BindingFlags.Instance).SetValue(o, value);

    private static void SetStatic(Type t, string name, object value) => FieldInfoOf(t, name, BindingFlags.Static).SetValue(null, value);

    private static void Out(string line)
    {
        Console.WriteLine(line.Replace("\r", " ").Replace("\n", " "));
        Console.Out.Flush();
    }
}
