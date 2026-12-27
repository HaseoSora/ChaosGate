using System.Net.Sockets;

namespace ChaosGate.Launcher;

public static class ServerProbe
{
    public const int TimeoutMs = 3500;
    private const int AgainMs = 2000;

    // A TCP connect to the game port: ICMP answers while the host is up and the server process is down.
    // One miss can be the player's own line, so it takes two in a row.
    public static async Task<bool?> ReachableAsync(string endpoint, CancellationToken ct = default)
    {
        if (!TryParse(endpoint, out var host, out var port))
            return null;
        try
        {
            for (var check = 1; ; check++)
            {
                using var socket = await Connector.OpenAsync(host, port, TimeoutMs, ct);
                if (socket != null)
                    return true;
                if (check == 2)
                    return false;
                await Task.Delay(AgainMs, ct);
            }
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
