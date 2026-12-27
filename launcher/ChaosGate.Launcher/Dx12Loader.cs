using System.Diagnostics;
using System.Text;

namespace ChaosGate.Launcher;

public sealed record InjectResult(int Code, string Status, string Log)
{
    public bool Ok => Code == Dx12Loader.Ok;
}

// Runs dx12\ChaosGate.Dx12Loader.exe, which loads the overlay into the DX12 client; the launcher itself never writes
// into another process.
public static class Dx12Loader
{
    public const int Ok = 0, Failed = 1, Inactive = 2;

    public static string LoaderPath => Path.Combine(LauncherSettings.AppDir, "dx12", "ChaosGate.Dx12Loader.exe");
    public static bool Available => File.Exists(LoaderPath);

    // Above the loader's own limits (4 min to find the client, 15 s load, up to 2 min for the overlay's ready signal).
    private static readonly TimeSpan Limit = TimeSpan.FromMinutes(7);

    /// <summary>Whether Vulkan has no device at all, so a game on Automatic starts with DX12. False when it can't be told.</summary>
    public static async Task<bool> NoVulkanDeviceAsync(string? loaderPath = null, TimeSpan? limit = null)
    {
        var psi = new ProcessStartInfo(loaderPath ?? LoaderPath, "--vulkan-devices")
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
        };
        try
        {
            using var p = Process.Start(psi);
            if (p == null)
                return false;
            using var stop = new CancellationTokenSource(limit ?? TimeSpan.FromSeconds(5));
            try
            {
                var text = await p.StandardOutput.ReadToEndAsync(stop.Token);
                await p.WaitForExitAsync(stop.Token);
                return p.ExitCode == 0 && text.Trim() == "DEVICES 0";
            }
            catch (OperationCanceledException)
            {
                Program.Log("vulkan check: no answer in time");
                p.Kill();
                return false;
            }
        }
        catch (Exception ex) when (ex is IOException or InvalidOperationException or System.ComponentModel.Win32Exception)
        {
            Program.Log("vulkan check: " + ex.Message);
            return false;
        }
    }

    public static async Task<InjectResult> RunAsync(string dataDir, string[] names, int? pid, DateTime startedUtc, string dllPath,
                                                    string? loaderPath = null, string? settingsPath = null,
                                                    string? officialLauncher = null, CancellationToken stop = default,
                                                    bool auto = false)
    {
        var exe = loaderPath ?? LoaderPath;
        if (!File.Exists(exe))
            return new(Failed, "The DX12 loader is missing. Download ChaosGate again.", "dx12 overlay: ChaosGate.Dx12Loader.exe missing");
        var psi = new ProcessStartInfo(exe)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = new UTF8Encoding(false),
        };
        psi.ArgumentList.Add("--data");
        psi.ArgumentList.Add(dataDir);
        foreach (var n in names)
        {
            psi.ArgumentList.Add("--name");
            psi.ArgumentList.Add(n);
        }
        if (pid is { } id)
        {
            psi.ArgumentList.Add("--pid");
            psi.ArgumentList.Add(id.ToString(System.Globalization.CultureInfo.InvariantCulture));
        }
        psi.ArgumentList.Add("--since");
        psi.ArgumentList.Add(new DateTimeOffset(startedUtc, TimeSpan.Zero).ToUnixTimeMilliseconds().ToString(System.Globalization.CultureInfo.InvariantCulture));
        if (settingsPath != null)
        {
            psi.ArgumentList.Add("--settings");
            psi.ArgumentList.Add(settingsPath);
        }
        if (auto)
        {
            psi.ArgumentList.Add("--auto");
            psi.ArgumentList.Add("yes");
        }
        if (officialLauncher != null)
        {
            psi.ArgumentList.Add("--launcher");
            psi.ArgumentList.Add(officialLauncher);
        }
        psi.ArgumentList.Add("--dll");
        psi.ArgumentList.Add(dllPath);

        Process p;
        try
        {
            p = Process.Start(psi) ?? throw new IOException("did not start");
        }
        catch (Exception ex) when (ex is IOException or System.ComponentModel.Win32Exception)
        {
            return new(Failed, "The DX12 overlay loader did not start. See the launcher log.", "dx12 overlay: loader did not start: " + ex.Message);
        }
        using (p)
        {
            using var limit = new CancellationTokenSource(Limit);
            using var either = CancellationTokenSource.CreateLinkedTokenSource(limit.Token, stop);
            using var kill = either.Token.Register(() =>
            {
                try { p.Kill(); }
                catch (Exception ex) when (ex is InvalidOperationException or System.ComponentModel.Win32Exception) { }
            });
            var stderr = p.StandardError.ReadToEndAsync();
            string status = "", log = "";
            while (await p.StandardOutput.ReadLineAsync() is { } line)
            {
                if (line.StartsWith("STATUS ", StringComparison.Ordinal))
                    status = line[7..];
                else if (line.StartsWith("LOG ", StringComparison.Ordinal))
                    log = log.Length == 0 ? line[4..] : log + "; " + line[4..];
            }
            await p.WaitForExitAsync();
            var errors = (await stderr).Trim();
            if (stop.IsCancellationRequested)
                return new(Inactive, "", "dx12 overlay: waiting for the game stopped by a new start");
            if (limit.IsCancellationRequested)
                return new(Failed, "The DX12 overlay loader stopped responding.", "dx12 overlay: loader stopped after 7 min");
            if (status.Length == 0)
                status = "The DX12 overlay could not be loaded. See the launcher log.";
            if (log.Length == 0)
                log = $"dx12 overlay: loader exit code {p.ExitCode}";
            if (errors.Length > 0)
                log += Environment.NewLine + (errors.Length > 1500 ? errors[..1500] : errors);
            return new(p.ExitCode is Ok or Inactive ? p.ExitCode : Failed, status, log);
        }
    }
}
