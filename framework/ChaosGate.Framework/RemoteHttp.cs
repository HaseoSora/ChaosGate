using System.Net;
using System.Net.Http.Headers;

namespace ChaosGate;

// HTTPS GET from this repository's GitHub releases. Redirects are followed by hand so every hop is checked.
internal static class RemoteHttp
{
    private static readonly Lazy<HttpClient> Client = new(() =>
    {
        var handler = new SocketsHttpHandler
        {
            AllowAutoRedirect = false,
            AutomaticDecompression = DecompressionMethods.None,
            UseCookies = false,
            ConnectTimeout = TimeSpan.FromSeconds(10),
            PooledConnectionLifetime = TimeSpan.FromMinutes(5),
        };
        var c = new HttpClient(handler) { Timeout = Timeout.InfiniteTimeSpan };
        c.DefaultRequestHeaders.UserAgent.Add(new ProductInfoHeaderValue("ChaosGate", UserAgentVersion));
        return c;
    });

    public static string UserAgentVersion = "1.0";

    public sealed class NotFoundException : IOException
    {
        public NotFoundException(string message) : base(message) { }
    }

    public static async Task<byte[]> GetBytes(string url, long cap, TimeSpan timeout)
    {
        using var ms = new MemoryStream();
        await Get(url, ms, cap, timeout).ConfigureAwait(false);
        return ms.ToArray();
    }

    public static async Task GetFile(string url, string path, long cap, TimeSpan timeout)
    {
        await using var f = new FileStream(path, FileMode.Create, FileAccess.Write);
        await Get(url, f, cap, timeout).ConfigureAwait(false);
    }

    private static async Task Get(string url, Stream into, long cap, TimeSpan timeout)
    {
        if (!Uri.TryCreate(url, UriKind.Absolute, out var uri))
            throw new IOException("not a valid address");
        using var cts = new CancellationTokenSource(timeout);
        try
        {
            for (var hop = 0; hop < 6; hop++)
            {
                if (!(hop == 0 ? PluginSignature.AllowedUrl(uri) : PluginSignature.AllowedHop(uri)))
                    throw new IOException($"address not allowed ({uri.Scheme}://{uri.Host})");
                using var req = new HttpRequestMessage(HttpMethod.Get, uri);
                using var resp = await Client.Value.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, cts.Token).ConfigureAwait(false);
                var code = (int)resp.StatusCode;
                if (code is 301 or 302 or 303 or 307 or 308)
                {
                    var loc = resp.Headers.Location ?? throw new IOException("redirect without a target");
                    uri = loc.IsAbsoluteUri ? loc : new Uri(uri, loc);
                    continue;
                }
                if (code == 404)
                    throw new NotFoundException($"HTTP 404 from {uri.Host}");
                if (code != 200)
                    throw new IOException($"HTTP {code} from {uri.Host}");
                if (resp.Content.Headers.ContentLength is { } len && len > cap)
                    throw new IOException($"file is larger than {cap / 1024} KB");
                await using var body = await resp.Content.ReadAsStreamAsync(cts.Token).ConfigureAwait(false);
                var buf = new byte[81920];
                long total = 0;
                int n;
                while ((n = await body.ReadAsync(buf, cts.Token).ConfigureAwait(false)) > 0)
                {
                    total += n;
                    if (total > cap)
                        throw new IOException($"file is larger than {cap / 1024} KB");
                    await into.WriteAsync(buf.AsMemory(0, n), cts.Token).ConfigureAwait(false);
                }
                return;
            }
            throw new IOException("too many redirects");
        }
        catch (OperationCanceledException) when (cts.IsCancellationRequested)
        {
            throw new IOException($"timed out after {timeout.TotalSeconds:0} s");
        }
    }
}
