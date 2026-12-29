using System.ComponentModel;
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

    // Longest wait for the next output line before the bridge is stopped; settings waits on the user.
    private static TimeSpan? QuietLimit(string verb) => verb switch
    {
        "settings" => null,
        "update" => TimeSpan.FromMinutes(10),
        "check-patcher" => TimeSpan.FromMinutes(2),
        _ => TimeSpan.FromSeconds(60),
    };

    /// <summary>Cancelling stops the bridge and throws OperationCanceledException; a silent bridge throws TimeoutException.</summary>
    public static async Task<BridgeResult> RunAsync(string verb, string root, IProgress<(int Percent, string Label)>? progress = null,
                                                   CancellationToken cancel = default)
    {
        if (!Available)
            return new BridgeResult(BridgeStatus.Unsupported, MainForm.MissingFilesText, new(), null);
        cancel.ThrowIfCancellationRequested();

        var psi = new ProcessStartInfo(BridgePath)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = new UTF8Encoding(false),
        };
        if (!WineMode.IsWine)
            psi.Environment["CHAOSGATE_RELAY"] = "1";
        psi.ArgumentList.Add(verb);
        psi.ArgumentList.Add("--root");
        psi.ArgumentList.Add(root);

        var limit = QuietLimit(verb);
        using var p = Process.Start(psi) ?? throw new IOException("ChaosGate.Bridge.exe did not start. Try again.");
        using var quiet = new CancellationTokenSource();
        using var stop = CancellationTokenSource.CreateLinkedTokenSource(cancel, quiet.Token);
        // Killing the bridge ends the pipe reads below, which do not observe tokens themselves.
        using var kill = stop.Token.Register(() => Kill(p));
        var stderr = p.StandardError.ReadToEndAsync(CancellationToken.None);
        var values = new Dictionary<string, string>();
        string? error = null, notes = null;
        while (true)
        {
            if (limit is { } l)
                quiet.CancelAfter(l);
            var line = await p.StandardOutput.ReadLineAsync(CancellationToken.None);
            if (line == null)
                break;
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
        quiet.CancelAfter(Timeout.InfiniteTimeSpan);
        await p.WaitForExitAsync(CancellationToken.None);
        cancel.ThrowIfCancellationRequested();
        if (quiet.IsCancellationRequested)
            throw new TimeoutException("The official launcher stopped responding. Try again.");
        var errText = (await stderr).Trim();
        if (error == null && errText.Length > 0)
            error = errText.Split('\n')[0].Trim();
        var status = Enum.IsDefined(typeof(BridgeStatus), p.ExitCode) ? (BridgeStatus)p.ExitCode : BridgeStatus.Failed;
        return new BridgeResult(status, error, values, notes);
    }

    private static void Kill(Process p)
    {
        try
        {
            if (!p.HasExited)
                p.Kill(entireProcessTree: true);
        }
        catch (InvalidOperationException) { }
        catch (Win32Exception) { }
        catch (NotSupportedException) { }
    }
}
