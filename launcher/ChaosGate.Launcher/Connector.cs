#nullable disable
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Linq;
using System.Net;
using System.Net.Sockets;
using System.Threading;
using System.Threading.Tasks;

namespace ChaosGate.Launcher;

// Also compiled into the bridge.
// Downloads and torrents can fill a router until it drops most new connections, so more are tried while the first one waits.
internal static class Connector
{
    // The first gap is longer than the way to a far server and back: a clear line opens one connection only.
    private static readonly int[] StartsMs = { 0, 500, 900, 1400, 2000, 2700, 3500, 4500, 5700, 7000 };

    /// <summary>Null when nothing answers within the limit. Throws when the server refuses.</summary>
    public static async Task<Socket> OpenAsync(string host, int port, int limitMs, CancellationToken cancel = default)
    {
        var clock = Stopwatch.StartNew();
        var open = new Dictionary<Task, Socket>();
        try
        {
            for (var next = 0; ;)
            {
                cancel.ThrowIfCancellationRequested();
                var now = (int)clock.ElapsedMilliseconds;
                var more = next < StartsMs.Length;
                if (now >= limitMs || (!more && open.Count == 0))
                    return null;
                if (more && now >= StartsMs[next])
                {
                    next++;
                    var s = IPAddress.TryParse(host, out var ip)
                        ? new Socket(ip.AddressFamily, SocketType.Stream, ProtocolType.Tcp)
                        : new Socket(SocketType.Stream, ProtocolType.Tcp);
                    open.Add(ConnectAsync(s, host, port), s);
                    continue;
                }
                using (var stop = CancellationTokenSource.CreateLinkedTokenSource(cancel))
                {
                    var pause = Task.Delay(Math.Min(more ? StartsMs[next] : limitMs, limitMs) - now, stop.Token);
                    var first = await Task.WhenAny(open.Keys.Append(pause)).ConfigureAwait(false);
                    stop.Cancel();
                    if (first == pause)
                        continue;
                    var socket = open[first];
                    var result = ((Task<SocketError>)first).Result;
                    if (result == SocketError.ConnectionRefused)
                        throw new SocketException((int)result);
                    open.Remove(first);
                    if (result == SocketError.Success)
                        return socket;
                    socket.Dispose();
                }
            }
        }
        finally
        {
            foreach (var s in open.Values)
                s.Dispose();
        }
    }

    private static async Task<SocketError> ConnectAsync(Socket s, string host, int port)
    {
        try
        {
            await Task.Factory.FromAsync(s.BeginConnect, s.EndConnect, host, port, null).ConfigureAwait(false);
            return SocketError.Success;
        }
        catch (SocketException ex)
        {
            return ex.SocketErrorCode;
        }
        catch (Exception ex) when (ex is InvalidOperationException or OperationCanceledException)
        {
            return SocketError.OperationAborted;
        }
    }
}
