using System.Diagnostics;
using System.Text.RegularExpressions;

namespace ChaosGate.Launcher;

/// <summary>Status is empty when the player closed the game; Log holds no path and no text from the game.</summary>
public sealed record EarlyExit(string Status, string Log, bool Crashed = false);

public static class StartWatch
{
    public static readonly TimeSpan Window = TimeSpan.FromSeconds(20);

    /// <summary>Waits for the game to end and disposes it; null when it still runs after the window.</summary>
    public static async Task<EarlyExit?> WaitAsync(Process game, string logsDir, bool overlay, string pluginOptions, TimeSpan? window = null,
                                                   string client = "")
    {
        using (game)
        {
            var clock = Stopwatch.StartNew();
            var sinceUtc = DateTime.UtcNow.AddSeconds(-5);
            using var limit = new CancellationTokenSource(window ?? Window);
            try
            {
                await game.WaitForExitAsync(limit.Token);
            }
            catch (OperationCanceledException)
            {
                return null;
            }
            var (code, ran) = (game.ExitCode, clock.Elapsed);
            if (ClientDlls.IsLoadFailure(code))
                return await Task.Run(() => DescribeLoadFailure(code, ran, client));
            return Describe(code, ran, NewestIncident(logsDir, game.Id, sinceUtc), overlay, pluginOptions);
        }
    }

    private static EarlyExit DescribeLoadFailure(int code, TimeSpan ran, string client)
    {
        var bad = new List<DllProblem>();
        string found;
        try
        {
            bad = ClientDlls.Check(client);
            found = bad.Count == 0 ? "every DLL the game names loads in ChaosGate" : string.Join("; ", bad);
        }
        catch (Exception ex)
        {
            found = "the game's DLLs could not be checked: " + ex.Message;
        }
        return new(ClientDlls.Status(code, bad, WineMode.HostSystem, WineMode.Version), $"game closed after {ran.TotalSeconds:0} s: exit code {GameExit.Text(code)}, {found}");
    }

    // The game exits with 1 after its own message box and a report, with 2 on an unknown or bad option and without a word, with 101 on a panic.
    public static EarlyExit Describe(int code, TimeSpan ran, (string File, string Trigger)? incident, bool overlay, string pluginOptions)
    {
        var log = $"game closed after {ran.TotalSeconds:0} s: exit code {GameExit.Text(code)}, trigger {incident?.Trigger ?? "none"}"
                  + (code == 2 ? ", plugin options " + (pluginOptions.Length == 0 ? "none" : pluginOptions) : "");
        if (code == 0)
            return new("", log);
        var status = code switch
        {
            // A game ended by force exits with 1 too.
            1 when incident == null => "The game closed right after it started.",
            1 => "The game could not start. The message it showed says why.",
            2 => "The game closed because it did not accept a start option. Start it from the official launcher.",
            _ => "The game crashed while starting." + (overlay && GameExit.IsCrash(code) ? " The next start can leave the plugins out." : ""),
        };
        return new(status + (incident is { } i ? $" Its report is {i.File}, in the Incidents folder under Game logs." : ""), log, GameExit.IsCrash(code));
    }

    /// <summary>The newest incident file the game wrote for this process: incident-(time)-(pid)-(n).log.</summary>
    public static (string File, string Trigger)? NewestIncident(string logsDir, int pid, DateTime sinceUtc)
    {
        try
        {
            var dir = new DirectoryInfo(Path.Combine(logsDir, "Incidents"));
            if (logsDir.Length == 0 || !dir.Exists)
                return null;
            var file = dir.GetFiles($"incident-*-{pid}-*.log")
                .Where(f => f.Name.Split('-') is { Length: 4 } p && p[2] == pid.ToString() && f.LastWriteTimeUtc >= sinceUtc)
                .OrderByDescending(f => f.LastWriteTimeUtc).ThenByDescending(f => f.Name, StringComparer.Ordinal).FirstOrDefault();
            if (file == null)
                return null;
            return (file.Name, Trigger(file));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }

    public static string Trigger(FileInfo incident)
    {
        using var s = new FileStream(incident.FullName, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        var head = new byte[2048];
        var text = System.Text.Encoding.UTF8.GetString(head, 0, s.ReadAtLeast(head, head.Length, throwOnEndOfStream: false));
        return Regex.Match(text, @"\btrigger=([A-Z_]{1,32})\b") is { Success: true } m ? m.Groups[1].Value : "unknown";
    }
}
