using System.Net.Sockets;

namespace ChaosGate.Launcher;

public static class ServerProbe
{
    public const int TimeoutMs = 3000;

    // A TCP connect to the game port: ICMP answers while the host is up and the server process is down.
    public static async Task<bool?> ReachableAsync(string endpoint, CancellationToken ct = default)
    {
        if (!TryParse(endpoint, out var host, out var port))
            return null;
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeout.CancelAfter(TimeoutMs);
        using var client = new TcpClient();
        try
        {
            await client.ConnectAsync(host, port, timeout.Token);
            return true;
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            return false;
        }
        catch (SocketException)
        {
            return false;
        }
    }

    public static bool TryParse(string endpoint, out string host, out int port)
    {
        host = "";
        port = 0;
        var e = endpoint.Trim();
        var colon = e.LastIndexOf(':');
        if (colon <= 0 || colon == e.Length - 1)
            return false;
        if (!int.TryParse(e.AsSpan(colon + 1), out port) || port is < 1 or > 65535)
            return false;
        host = e[..colon].Trim('[', ']');
        return host.Length > 0;
    }
}
