using System.Diagnostics;
using System.Text;

namespace ChaosGate.Launcher;

public enum BridgeStatus { Ok = 0, Failed = 1, Unsupported = 2, PatcherUpdate = 3 }

public sealed record BridgeResult(BridgeStatus Status, string? Error, Dictionary<string, string> Values, string? Notes);

// Runs the official patcher's own code through ChaosGate.Bridge.exe.
public static class BridgeClient
{
    public static string BridgePath => Path.Combine(LauncherSettings.AppDir, "bridge", "ChaosGate.Bridge.exe");
    public static bool Available => File.Exists(BridgePath);

    public static async Task<BridgeResult> RunAsync(string verb, string root, IProgress<(int Percent, string Label)>? progress = null,
                                                   CancellationToken cancel = default)
    {
        if (!Available)
            return new BridgeResult(BridgeStatus.Unsupported, "ChaosGate.Bridge.exe is missing.", new(), null);

        var psi = new ProcessStartInfo(BridgePath)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = new UTF8Encoding(false),
        };
        psi.ArgumentList.Add(verb);
        psi.ArgumentList.Add("--root");
        psi.ArgumentList.Add(root);

        using var p = Process.Start(psi) ?? throw new IOException("Bridge did not start.");
        var stderr = p.StandardError.ReadToEndAsync(cancel);
        var values = new Dictionary<string, string>();
        string? error = null, notes = null;
        string? line;
        while ((line = await p.StandardOutput.ReadLineAsync(cancel)) != null)
        {
            if (line.StartsWith("PROGRESS ", StringComparison.Ordinal))
            {
                var rest = line[9..];
                var space = rest.IndexOf(' ');
                if (space > 0 && int.TryParse(rest[..space], out var pct))
                    progress?.Report((pct, rest[(space + 1)..]));
            }
            else if (line.StartsWith("RESULT ", StringComparison.Ordinal))
            {
                var kv = line[7..];
                var eq = kv.IndexOf('=');
                if (eq > 0)
                    values[kv[..eq]] = kv[(eq + 1)..];
            }
            else if (line.StartsWith("NOTES ", StringComparison.Ordinal))
            {
                try { notes = Encoding.UTF8.GetString(Convert.FromBase64String(line[6..])); }
                catch (FormatException) { }
            }
            else if (line.StartsWith("ERROR ", StringComparison.Ordinal))
            {
                error = line[6..];
            }
        }
        await p.WaitForExitAsync(cancel);
        var errText = (await stderr).Trim();
        if (error == null && errText.Length > 0)
            error = errText.Split('\n')[0].Trim();
        var status = Enum.IsDefined(typeof(BridgeStatus), p.ExitCode) ? (BridgeStatus)p.ExitCode : BridgeStatus.Failed;
        return new BridgeResult(status, error, values, notes);
    }
}
