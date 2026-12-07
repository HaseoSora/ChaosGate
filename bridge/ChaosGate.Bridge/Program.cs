using System;
using System.Diagnostics;
using System.IO;
using System.Net;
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
        if (args.Length != 3 || args[1] != "--root")
        {
            Console.WriteLine("ERROR usage: ChaosGate.Bridge <check-patcher|update|settings|notes> --root <install>");
            return Failed;
        }
        string root = Path.GetFullPath(args[2]);
        if (!File.Exists(Path.Combine(root, Worker.OfficialExe)) || !File.Exists(Path.Combine(root, "Data", "launcher.json")))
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
}

public sealed class Worker : MarshalByRefObject
{
    internal const string OfficialExe = "Re-Fragment Launcher.exe";
    private const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic;

    private Assembly _official;

    public int Run(string verb, string root)
    {
        try
        {
            string exe = Path.Combine(root, OfficialExe);
            Out("RESULT patcher=" + FileVersionInfo.GetVersionInfo(exe).FileVersion);
            string hash = Sha256(exe);
            if (Array.IndexOf(Supported, hash) < 0)
            {
                Out("ERROR This version of the official launcher is not supported yet (sha256 " + hash.Substring(0, 12) + "). Use the official launcher.");
                return Program.Unsupported;
            }
            _official = Assembly.LoadFrom(exe);
            ServicePointManager.SecurityProtocol = SecurityProtocolType.Tls12;
            SetStatic(T("LauncherConfig"), "FilePath", Path.Combine(root, "Data", "launcher.json"));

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
        catch (Exception ex)
        {
            Exception inner = ex;
            while ((inner is TargetInvocationException || inner is TypeInitializationException) && inner.InnerException != null)
                inner = inner.InnerException;
            if (inner is MissingMemberException || inner is TargetParameterCountException || inner is AmbiguousMatchException
                || inner is InvalidCastException || (inner is ArgumentException && inner == ex))
            {
                Out("ERROR This version of the official launcher is not supported yet (" + inner.Message + "). Use the official launcher.");
                return Program.Unsupported;
            }
            Out("ERROR " + (string.IsNullOrEmpty(inner.Message) ? inner.GetType().Name : inner.Message));
            return Program.Failed;
        }
    }

    // Official launcher builds whose Launcher.Execute public path this bridge mirrors.
    private static readonly string[] Supported =
    {
        "d3ed607036df9ef3fc1971e4e2589e41de9e30dbb01d72b8d411aa3a4922a416", // 0.1.10.0
    };

    private static string Sha256(string path)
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
        object config = Static(T("LauncherConfig"), "Load");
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

    private int Settings()
    {
        object config = Static(T("LauncherConfig"), "Load");
        Type store = T("SettingsStore");
        SetStatic(store, "Client", (string)Field(config, "public_client"));
        if ((bool)Static(store, "Running"))
        {
            Out("ERROR Close the game before changing its settings.");
            return Program.Failed;
        }
        object model = (bool)Field(config, "public_split_settings")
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
        _official.GetType("ReFragmentedLauncher." + name) ?? throw new MissingMemberException("type " + name);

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
