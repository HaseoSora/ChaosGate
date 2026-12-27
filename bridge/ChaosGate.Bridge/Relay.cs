using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Threading.Tasks;
using ChaosGate.Launcher;

namespace ChaosGate.Bridge;

// Sends the official launcher's requests through a loopback port that connects with several tries.
// It passes the encrypted bytes on as they are, so TLS and the certificate checks still end at the server.
internal sealed class Relay : IWebRequestCreate
{
    // Below the 10 s the official code waits.
    private const int LimitMs = 9000;

    private static readonly Dictionary<string, TcpListener> Ports = new Dictionary<string, TcpListener>(StringComparer.OrdinalIgnoreCase);

    internal static bool Running { get; private set; }

    /// <summary>Some request found no server at the other end.</summary>
    internal static bool Unanswered { get; private set; }

    internal static void Start()
    {
        // CreateDefault below looks up the scheme only, so it still reaches the built-in creator.
        Running = WebRequest.RegisterPrefix("https://", new Relay());
    }

    internal static void Stop()
    {
        Running = false;
        lock (Ports)
        {
            foreach (TcpListener l in Ports.Values)
                l.Stop();
            Ports.Clear();
        }
    }

    public WebRequest Create(Uri uri)
    {
        if (!Running)
            return WebRequest.CreateDefault(uri);
        try
        {
            var near = new UriBuilder(uri) { Host = "127.0.0.1", Port = PortFor(uri.Host, uri.Port) };
            var request = (HttpWebRequest)WebRequest.CreateDefault(near.Uri);
            // Also the name TLS asks for and checks.
            request.Host = uri.Authority;
            return request;
        }
        catch (Exception ex) when (ex is SocketException || ex is ArgumentException)
        {
            return WebRequest.CreateDefault(uri);
        }
    }

    private static int PortFor(string host, int port)
    {
        lock (Ports)
        {
            string key = host + ":" + port;
            if (!Ports.TryGetValue(key, out TcpListener listener))
            {
                listener = new TcpListener(IPAddress.Loopback, 0);
                listener.Start();
                Ports.Add(key, listener);
                _ = AcceptAsync(listener, host, port);
            }
            return ((IPEndPoint)listener.LocalEndpoint).Port;
        }
    }

    private static async Task AcceptAsync(TcpListener listener, string host, int port)
    {
        try
        {
            while (true)
                _ = CarryAsync(await listener.AcceptSocketAsync().ConfigureAwait(false), host, port);
        }
        catch (Exception ex) when (ex is SocketException || ex is ObjectDisposedException || ex is InvalidOperationException) { }
    }

    private static async Task CarryAsync(Socket near, string host, int port)
    {
        using (near)
        using (Socket far = await ReachAsync(host, port).ConfigureAwait(false))
        {
            if (far == null)
                return;
            near.NoDelay = true;
            await Task.WhenAll(CopyAsync(near, far), CopyAsync(far, near)).ConfigureAwait(false);
        }
    }

    private static async Task<Socket> ReachAsync(string host, int port)
    {
        // The official code asks a second time after a dead connection.
        if (Unanswered)
            return null;
        Socket far = null;
        try { far = await Connector.OpenAsync(host, port, LimitMs).ConfigureAwait(false); }
        catch (SocketException) { }
        if (far == null)
            Unanswered = true;
        else
            far.NoDelay = true;
        return far;
    }

    private static async Task CopyAsync(Socket from, Socket to)
    {
        try
        {
            using (var a = new NetworkStream(from))
            using (var b = new NetworkStream(to))
                await a.CopyToAsync(b, 65536).ConfigureAwait(false);
            // Closing at once resets the connection, and the reader loses an answer it has not read yet.
            to.Shutdown(SocketShutdown.Send);
        }
        catch (Exception ex) when (ex is IOException || ex is SocketException || ex is ObjectDisposedException)
        {
            from.Dispose();
            to.Dispose();
        }
    }
}
