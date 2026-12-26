using System;
using System.Threading;
using System.Threading.Tasks;
using System.Runtime.InteropServices;
using System.IO;

namespace SkillVoiceCallouts;

// Each playback uses a separate waveOut handle. The gain is applied to our PCM,
// not to the game's sound mixer or to the Windows device volume.
public sealed class VoicePlayer : IDisposable
{
    readonly object sync = new();
    CancellationTokenSource? current;
    Task active = Task.CompletedTask;
    bool disposed;
    public string Status {get; private set;} = "Ready";
    public void Play(VoiceCatalog catalog,int language,int voice,int skill,int volume)
    {
        lock(sync)
        {
            if(disposed)return;
            current?.Cancel();
            var previous=active;
            var tokenSource=new CancellationTokenSource();
            current=tokenSource;
            active=Task.Run(async () =>
            {
                try {
                    await previous.ConfigureAwait(false);
                    if(tokenSource.IsCancellationRequested)return;
                    if(volume<=0){Status="Muted";return;}
                    byte[] pcm=catalog.ReadPcm(language,voice,skill);
                    int peak=0; long energy=0;
                    for(int i=0;i<pcm.Length;i+=2){
                        int x=(short)(pcm[i]|(pcm[i+1]<<8));
                        peak=Math.Max(peak,Math.Abs(x));energy+=(long)x*x;
                        short y=(short)(x*Math.Clamp(volume,0,100)/100);
                        pcm[i]=(byte)y;pcm[i+1]=(byte)(y>>8);
                    }
                    if(peak<512 || Math.Sqrt((double)energy/(pcm.Length/2))<32){
                        Status="Recording is silent; skipped.";return;
                    }
                    tokenSource.Token.ThrowIfCancellationRequested();
                    Status="Playing "+catalog.SkillName(skill);
                    PlayPcm(pcm,tokenSource.Token);
                    if(!tokenSource.IsCancellationRequested)Status="Played "+catalog.SkillName(skill);
                }
                catch(OperationCanceledException){}
                catch(Exception e){Status="Audio error: "+e.Message;}
                finally {lock(sync){if(ReferenceEquals(current,tokenSource))current=null;tokenSource.Dispose();}}
            });
        }
    }
    public void Stop(){lock(sync){current?.Cancel();Status="Stopped";}}
    public void Dispose(){lock(sync){disposed=true;current?.Cancel();} }

    [StructLayout(LayoutKind.Sequential, Pack=2)]
    struct WAVEFORMATEX {public ushort FormatTag,Channels;public uint SamplesPerSec,AvgBytesPerSec;public ushort BlockAlign,BitsPerSample,ExtraSize;}
    [StructLayout(LayoutKind.Sequential)]
    struct WAVEHDR {public IntPtr Data;public uint BufferLength,BytesRecorded;public UIntPtr User;public uint Flags,Loops;public IntPtr Next;public UIntPtr Reserved;}
    [DllImport("winmm.dll")] static extern uint waveOutOpen(out IntPtr handle,uint device,ref WAVEFORMATEX fmt,IntPtr callback,IntPtr instance,uint flags);
    [DllImport("winmm.dll")] static extern uint waveOutPrepareHeader(IntPtr h,IntPtr header,uint size);
    [DllImport("winmm.dll")] static extern uint waveOutWrite(IntPtr h,IntPtr header,uint size);
    [DllImport("winmm.dll")] static extern uint waveOutReset(IntPtr h);
    [DllImport("winmm.dll")] static extern uint waveOutUnprepareHeader(IntPtr h,IntPtr header,uint size);
    [DllImport("winmm.dll")] static extern uint waveOutClose(IntPtr h);
    static void Check(uint error,string what){if(error!=0)throw new IOException(what+" (WinMM "+error+")");}
    public static void PlayPcm(byte[] pcm,CancellationToken token)
    {
        if(pcm.Length==0||pcm.Length%2!=0)throw new ArgumentException("Invalid PCM buffer.");
        token.ThrowIfCancellationRequested();
        var format=new WAVEFORMATEX{FormatTag=1,Channels=1,SamplesPerSec=VoiceCatalog.Rate,AvgBytesPerSec=VoiceCatalog.Rate*2,BlockAlign=2,BitsPerSample=16};
        IntPtr handle=IntPtr.Zero,header=IntPtr.Zero;GCHandle pin=default;bool prepared=false,written=false;
        uint size=(uint)Marshal.SizeOf<WAVEHDR>();
        try{
            Check(waveOutOpen(out handle,uint.MaxValue,ref format,IntPtr.Zero,IntPtr.Zero,0),"Could not open default audio output");
            pin=GCHandle.Alloc(pcm,GCHandleType.Pinned);
            header=Marshal.AllocHGlobal((int)size);
            Marshal.StructureToPtr(new WAVEHDR{Data=pin.AddrOfPinnedObject(),BufferLength=(uint)pcm.Length},header,false);
            Check(waveOutPrepareHeader(handle,header,size),"Could not prepare voice");prepared=true;
            Check(waveOutWrite(handle,header,size),"Could not play voice");written=true;
            var until=Environment.TickCount64+pcm.Length*1000L/(VoiceCatalog.Rate*2)+3000;
            while((Marshal.PtrToStructure<WAVEHDR>(header).Flags&1)==0){
                if(token.IsCancellationRequested||Environment.TickCount64>until)break;
                token.WaitHandle.WaitOne(15);
            }
        }
        finally{
            if(handle!=IntPtr.Zero){
                if(written)waveOutReset(handle);
                if(prepared){
                    uint error=waveOutUnprepareHeader(handle,header,size);
                    for(int i=0;i<20 && error==33;i++){Thread.Sleep(10);error=waveOutUnprepareHeader(handle,header,size);}
                    if(error!=0){ // Do not free memory still owned by a failed driver.
                        waveOutClose(handle);throw new IOException("Voice output did not release the buffer (WinMM "+error+").");
                    }
                }
                waveOutClose(handle);
            }
            if(header!=IntPtr.Zero)Marshal.FreeHGlobal(header);
            if(pin.IsAllocated)pin.Free();
        }
    }
}
