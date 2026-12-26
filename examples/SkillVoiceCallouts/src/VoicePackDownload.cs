using System;
using System.IO;
using System.Net;
using System.Net.Http;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;
using System.Runtime.CompilerServices;

[assembly: InternalsVisibleTo("VoiceTests")]

namespace SkillVoiceCallouts;

// Opt-in, pinned release asset. No request is sent at initialization,
// during play, or through the voice settings unless Download is clicked.
public static class VoicePackDownload
{
    public const string Url="https://github.com/HaseoSora/Skill-Voice-Callouts/releases/download/voice-pack-v1/Quarantine-Skill-Voices-Lossless.zip";
    public const string Sha256="E8ED0E49B121A15CED384CB8AD5D19C3F22E8F5BC4DD837449583074AAF02CD1";
    public const long Size=343398386;

    static bool Allowed(Uri uri)=>uri.IsAbsoluteUri&&uri.Scheme==Uri.UriSchemeHttps&&uri.IsDefaultPort&&
        string.IsNullOrEmpty(uri.UserInfo)&&uri.Host is "github.com" or "release-assets.githubusercontent.com" or "objects.githubusercontent.com";

    public static async Task DownloadAsync(string configDirectory,Action<string> progress,CancellationToken cancellation)
    {
        using var timeout=CancellationTokenSource.CreateLinkedTokenSource(cancellation);
        timeout.CancelAfter(TimeSpan.FromMinutes(20));
        var token=timeout.Token;
        using var handler=new HttpClientHandler{AllowAutoRedirect=false,UseCookies=false};
        using var client=new HttpClient(handler){Timeout=Timeout.InfiniteTimeSpan};
        client.DefaultRequestHeaders.UserAgent.ParseAdd("SkillVoiceCallouts/1.0.1");
        var uri=new Uri(Url);
        for(int i=0;i<6;i++){
            if(!Allowed(uri))throw new InvalidDataException("Unexpected voice pack download host or scheme.");
            progress("Connecting to the voice pack release...");
            using var response=await client.GetAsync(uri,HttpCompletionOption.ResponseHeadersRead,token).ConfigureAwait(false);
            if(response.StatusCode is HttpStatusCode.MovedPermanently or HttpStatusCode.Redirect or HttpStatusCode.RedirectMethod or HttpStatusCode.TemporaryRedirect or HttpStatusCode.PermanentRedirect){
                var redirect=response.Headers.Location??throw new InvalidDataException("Missing release redirect.");
                uri=redirect.IsAbsoluteUri?redirect:new Uri(uri,redirect);
                continue;
            }
            response.EnsureSuccessStatusCode();
            if(response.Content.Headers.ContentLength is long length&&length!=Size)
                throw new InvalidDataException("Unexpected voice pack download size.");
            using var input=await response.Content.ReadAsStreamAsync(token).ConfigureAwait(false);
            await VerifyAndInstallAsync(input,configDirectory,Size,Convert.FromHexString(Sha256),progress,
                path=>{using var pack=VoiceCatalog.FromPack(path);if(pack.PackFormat!=2)throw new InvalidDataException("Expected lossless FLAC voice pack.");},token).ConfigureAwait(false);
            return;
        }
        throw new InvalidDataException("Too many release redirects.");
    }

    // Stage in the destination directory so an interrupted/incorrect download
    // cannot truncate, replace, or become a usable existing archive. The zip
    // layout is checked before the final rename and is never extracted.
    internal static async Task VerifyAndInstallAsync(Stream input,string directory,long size,byte[] expectedHash,
        Action<string> progress,Action<string> validate,CancellationToken token)
    {
        if(size<=0||expectedHash.Length!=32)throw new ArgumentException("Invalid pinned release metadata.");
        Directory.CreateDirectory(directory);
        string target=Path.Combine(directory,VoiceCatalog.PackFileName);
        string partial=Path.Combine(directory,VoiceCatalog.PackFileName+"."+Guid.NewGuid().ToString("N")+".part");
        bool staged=false;
        try{
            using var hash=IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            long total=0;
            long nextProgress=0;
            using(var output=new FileStream(partial,FileMode.CreateNew,FileAccess.Write,FileShare.None,131072,FileOptions.Asynchronous|FileOptions.SequentialScan)){
                staged=true;
                byte[] buffer=new byte[131072];
                while(true){
                    int n=await input.ReadAsync(buffer.AsMemory(),token).ConfigureAwait(false);
                    if(n==0)break;
                    if(n>size-total)throw new InvalidDataException("Voice pack exceeds expected size.");
                    await output.WriteAsync(buffer.AsMemory(0,n),token).ConfigureAwait(false);
                    hash.AppendData(buffer,0,n);total+=n;
                    if(total>=nextProgress){
                        progress($"Downloading voice pack: {100.0*total/size:0}% ({total/1048576.0:0.0} / {size/1048576.0:0.0} MiB)");
                        nextProgress=total+1048576;
                    }
                }
                if(total!=size)throw new InvalidDataException("Voice pack download is incomplete.");
                await output.FlushAsync(token).ConfigureAwait(false);
            }
            progress("Checking SHA-256 and voice pack layout...");
            if(!CryptographicOperations.FixedTimeEquals(hash.GetHashAndReset(),expectedHash))
                throw new InvalidDataException("Voice pack SHA-256 mismatch. Nothing was installed.");
            token.ThrowIfCancellationRequested();
            validate(partial);
            token.ThrowIfCancellationRequested();
            File.Move(partial,target,true);staged=false;
        }finally{
            if(staged)try{File.Delete(partial);}catch(IOException){}catch(UnauthorizedAccessException){}
        }
    }
}
