using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;

namespace ChaosGate.Bridge;

// Checks that every member the bridge calls exists with the expected shape. Loads reflection-only, so no official code runs.
internal static class Probe
{
    private const BindingFlags Any = BindingFlags.Public | BindingFlags.NonPublic;
    private const string Str = "System.String", Bool = "System.Boolean", Void = "System.Void";
    private const string Model = "System.Collections.Generic.Dictionary`2[[System.String, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089],[System.Object, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089]]";

    internal static int Run(string exe)
    {
        string dir = Path.GetDirectoryName(Path.GetFullPath(exe));
        ResolveEventHandler resolve = (_, e) =>
        {
            string local = Path.Combine(dir, new AssemblyName(e.Name).Name + ".dll");
            return File.Exists(local) ? Assembly.ReflectionOnlyLoadFrom(local) : Assembly.ReflectionOnlyLoad(AppDomain.CurrentDomain.ApplyPolicy(e.Name));
        };
        AppDomain.CurrentDomain.ReflectionOnlyAssemblyResolve += resolve;
        try
        {
            Assembly asm = Assembly.ReflectionOnlyLoadFrom(exe);
            var missing = Check(asm);
            foreach (string m in missing)
                Out("MISSING " + m);
            Out("RESULT probe=" + (missing.Count == 0 ? "ok" : "missing"));
            return missing.Count == 0 ? Program.Ok : Program.Unsupported;
        }
        finally
        {
            AppDomain.CurrentDomain.ReflectionOnlyAssemblyResolve -= resolve;
        }
    }

    private static List<string> Check(Assembly asm)
    {
        var missing = new List<string>();
        Type T(string name)
        {
            Type t = asm.GetType("Launcher." + name) ?? asm.GetType("ReFragmentedLauncher." + name);
            if (t == null)
                missing.Add("type " + name);
            return t;
        }
        void M(Type t, string name, bool isStatic, string ret, params string[] args)
        {
            if (t == null)
                return;
            var kind = (isStatic ? BindingFlags.Static : BindingFlags.Instance) | Any;
            var hits = t.GetMethods(kind).Where(m => m.Name == name).ToArray();
            if (hits.Length != 1)
            {
                missing.Add(t.Name + "." + name + (hits.Length == 0 ? "" : " (overloaded)"));
                return;
            }
            var m0 = hits[0];
            var ps = m0.GetParameters();
            bool shape = (ret == null || m0.ReturnType.FullName == ret) && ps.Length == args.Length
                         && args.Select((a, i) => a == null || ps[i].ParameterType.FullName == a).All(x => x);
            if (!shape)
                missing.Add(t.Name + "." + name + " signature " + m0);
        }
        Type F(Type t, string name, bool isStatic, string type)
        {
            if (t == null)
                return null;
            var f = t.GetField(name, (isStatic ? BindingFlags.Static : BindingFlags.Instance) | Any);
            if (f == null || (type != null && f.FieldType.FullName != type))
            {
                missing.Add(t.Name + "." + name + (f == null ? "" : " type " + f.FieldType.FullName));
                return null;
            }
            return f.FieldType;
        }

        Type config = T("LauncherConfig");
        string configName = config?.FullName;
        F(config, "FilePath", true, Str);
        foreach (string f in new[] { "public_client", "public_sha256", "public_version", "public_endpoint" })
            F(config, f, false, Str);
        F(config, "public_split_settings", false, Bool);
        if (config != null && config.GetMethods(BindingFlags.Static | Any).Any(m => m.Name == "LoadBound"))
            M(config, "LoadBound", true, configName);
        else
            M(config, "Load", true, configName);
        M(config, "Save", false, Void);

        Type emergency = T("EmergencyLauncherUpdate");
        M(emergency, "Fetch", true, "System.Byte[]", Str, "System.Int32");
        M(emergency, "Stage", true, Str, Str, "System.Func`3[[System.String, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089],[System.Int32, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089],[System.Byte[], mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089]]");

        Type updates = T("Updates");
        M(updates, "EnsurePublicCurrent", true, null, configName, "System.Action`2[[System.Int32, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089],[System.String, mscorlib, Version=4.0.0.0, Culture=neutral, PublicKeyToken=b77a5c561934e089]]");
        M(updates, "Hash", true, Str, Str);
        M(updates, "PreparePlay", true, null, Str, Bool, Str);
        M(updates, "PublicNotes", true, Str);
        var ensure = updates?.GetMethods(BindingFlags.Static | Any).FirstOrDefault(m => m.Name == "EnsurePublicCurrent");
        if (ensure != null)
        {
            Type feed = ensure.ReturnType;
            F(feed, "endpoint", false, Str);
            Type releases = F(feed, "releases", false, null);
            if (releases != null && !releases.IsArray)
                missing.Add(feed.Name + ".releases is not an array");
            else if (releases != null)
                F(releases.GetElementType(), "version", false, Str);
        }

        if (updates != null && updates.GetMethods(BindingFlags.Static | Any).Any(m => m.Name == "BrandClient"))
        {
            M(updates, "BrandClient", true, Str, Str);
            M(updates, "Quote", true, Str, Str);
            M(updates, "PreparePlay", true, "System.Diagnostics.ProcessStartInfo", Str, Bool, Str);
            Type deployment = F(config, "deployment", false, null);
            F(deployment, "GameUpdates", false, Str);
            Type deploymentType = T("Deployment");
            M(deploymentType, "Read", true, deploymentType?.FullName);
            if (ensure != null)
                F(ensure.ReturnType, "discover_server", false, Bool);
        }

        Type store = T("SettingsStore");
        F(store, "Client", true, Str);
        M(store, "Running", true, Bool);
        M(store, "Read", true, Model);
        M(store, "ReadPublic", true, Model, Str);

        Type dialog = T("SettingsDialog");
        if (dialog != null && !dialog.GetConstructors(BindingFlags.Instance | Any).Any(c =>
            {
                var ps = c.GetParameters();
                return ps.Length == 2 && ps[0].ParameterType.FullName == Model && ps[1].ParameterType.FullName == configName;
            }))
            missing.Add("SettingsDialog(model, config) constructor");
        if (dialog != null && !IsForm(dialog))
            missing.Add("SettingsDialog is not a Form");
        return missing;
    }

    private static bool IsForm(Type t)
    {
        for (; t != null; t = t.BaseType)
            if (t.FullName == "System.Windows.Forms.Form")
                return true;
        return false;
    }

    private static void Out(string line)
    {
        Console.WriteLine(line.Replace("\r", " ").Replace("\n", " "));
        Console.Out.Flush();
    }
}
