using System;
using System.Buffers.Binary;
using System.Diagnostics;
using System.IO;
using System.Security.Cryptography;
using System.Threading.Tasks;
using ChaosGate;

namespace SkillVoiceCallouts;

// The reviewed Epitaph v0.1.825a native field-tick has a persistent local
// FieldPlayerAction at field+0xB838. At entry RDX is the field object, NOT a
// remote actor. The action importer copies generation, skill_id, act and
// drawn from FieldPlayerAction into this local state. No game state writes.
public readonly record struct LocalAction(uint Generation, ushort SkillId, ushort Flags,
    byte Act, byte Drawn, byte State)
{
    public const int Size=0x31;
    public bool Active => State < 2 && Drawn < 2;
    // Live logs show request flag 0x0001 followed by execution flag 0x0002,
    // with a new generation for each. Only the execution is voiced.
    // Extended spells emit a new generation with execution flags still set
    // but act=0 after the cast animation. It is cleanup, not a new cast.
    // Do not use a time cooldown: successive genuine casts must still play.
    public bool Executing => Active && (Flags & 3)==2 && Act!=0;
    public bool NamedSkill => SkillId >= VoiceCatalog.SkillMin && SkillId <= VoiceCatalog.SkillMax;
    public static LocalAction Read(ReadOnlySpan<byte> bytes) => new(
        BinaryPrimitives.ReadUInt32LittleEndian(bytes[0x20..]),
        BinaryPrimitives.ReadUInt16LittleEndian(bytes[0x2a..]),
        BinaryPrimitives.ReadUInt16LittleEndian(bytes[0x28..]),
        bytes[0x2d],bytes[0x2e],bytes[0x30]);
    public override string ToString() => $"generation={Generation}, skill={SkillId}, act={Act}, flags=0x{Flags:X4}, drawn={Drawn}, state={State}";
}

// Separate state machine so the staged-cast, idle, repeated-frame and
// consecutive same-skill cases can be tested outside Epitaph. Only a new
// active skill generation plays; changing phases within it doesn't replay.
public sealed class LocalCastDetector
{
    ulong field;
    uint generation;
    bool baseline, played;
    public void Reset(){field=0;generation=0;baseline=false;played=false;}
    public bool Observe(ulong owner,LocalAction action)
    {
        if(!baseline || owner!=field)
        {
            field=owner;generation=action.Generation;baseline=true;
            played=action.Executing&&action.NamedSkill;
            return false;
        }
        if(generation!=action.Generation)
        {
            generation=action.Generation;played=false;
        }
        if(!action.Executing || !action.NamedSkill || played)return false;
        played=true;return true;
    }
    public static int ClassFor(int skill,int detectedClass) => VoiceCatalog.IsSkillForClass(detectedClass,skill)?detectedClass:-1;
}
// Native HUD stores the logged-in character's class separately from the
// viewed status-page class (which can refer to another player). The own
// identity tag and nonzero ID guard against pre-login/default data.
public static class LocalCharacterClass
{
    public const int ClassOffset=0x51CA, OwnIdentityOffset=0x5346, IdentitySize=17;
    public static LocalCharacterIdentity? DecodeIdentity(byte classId,ReadOnlySpan<byte> ownIdentity) {
        if(classId>=VoiceCatalog.Classes.Length||ownIdentity.Length!=IdentitySize||ownIdentity[0]!=1)return null;
        var id=new Guid(ownIdentity[1..]);
        return id==Guid.Empty?null:new LocalCharacterIdentity(classId,id);
    }
    public static int Decode(byte classId,ReadOnlySpan<byte> ownIdentity) => DecodeIdentity(classId,ownIdentity)?.ClassId??-1;
}

// This is the local character identity already used by the native HUD to
// identify its own player among other actors. Cache it as a value, not a
// session address or model/class index. Only a derived key is persisted.
public readonly record struct LocalCharacterIdentity(int ClassId,Guid Id)
{
    public bool Valid => ClassId>=0&&ClassId<VoiceCatalog.Classes.Length&&Id!=Guid.Empty;
    public string? ProfileKey(){
        if(!Valid)return null;
        Span<byte> input=stackalloc byte[17];
        Id.TryWriteBytes(input[..16]);
        input[16]=(byte)ClassId;
        return Convert.ToHexString(SHA256.HashData(input));
    }
}
// Single root source. The verified session dispatcher branches on
// Original client session+0x21060: 11 => town (session+0x6F50), 12 => field
// (session+0xEBF0). Each embedded scene's first dword is an Option tag
// (2 = absent). The native wrappers increment their own tick counters,
// independently of our plugin. Keep one root armed until a playable session is captured; release during play.
public readonly record struct SceneStamp(byte Mode,ulong Counter)
{
    public const byte Town=11,Field=12;
    public const int ModeOffset=0x21060,TownOffset=0x6F50,FieldOffset=0xEBF0;
    public const int TownCounter=0x7020,FieldCounter=0xB550,FieldHudOffset=0x80,ActionOffset=0xB838;
    public static bool IsPlayable(byte mode,uint sceneTag)=>mode is Town or Field && sceneTag<2;
    public int SceneOffset=>Mode==Town?TownOffset:FieldOffset;
    public int HudOffset=>SceneOffset+(Mode==Field?FieldHudOffset:0);
}
public enum PulseState { Waiting, Fresh, Expired }
public sealed class ScenePulse
{
    public const long StaleMs=1000;
    SceneStamp? last;
    long lastAdvance;
    public bool SceneChanged{get;private set;}
    public void Reset(){last=null;lastAdvance=0;SceneChanged=false;}
    public PulseState Observe(SceneStamp current,long now)
    {
        SceneChanged=last==null||last.Value.Mode!=current.Mode||current.Counter<last.Value.Counter;
        if(SceneChanged){last=current;lastAdvance=now;return PulseState.Waiting;}
        if(current.Counter!=last!.Value.Counter){last=current;lastAdvance=now;return PulseState.Fresh;}
        return now-lastAdvance>=StaleMs?PulseState.Expired:PulseState.Waiting;
    }
}

public sealed record ClientLayout(int TickRva,int ModeOffset,int FieldOffset,int TownCounter,string Signature)
{
    public const string Original="E70766ED4BB0A969A14AC7FF4F3508C6E336C91A54A72740D977DA1E65D63655";
    public const string Update="32BFBABE4E84B421B1BF53BC26479060AE5724C32219B293B8EE512C398702FD";
    public static ClientLayout? ForHash(string hash)=>hash switch {
        Original=>new(0x4B14C0,SceneStamp.ModeOffset,SceneStamp.FieldOffset,SceneStamp.TownCounter,
            "554157415641554154565753B8C82B0000E8CA3EFF004829C4488DAC2480000000"),
        Update=>new(0x4BA5C0,0x210F0,0xEC80,0x70A8,
            "554157415641554154565753B8C82B0000E80ADA00014829C4488DAC2480000000"),
        _=>null
    };
    public int Scene(byte mode)=>mode==SceneStamp.Town?SceneStamp.TownOffset:FieldOffset;
    public int Counter(byte mode)=>mode==SceneStamp.Town?TownCounter:SceneStamp.FieldCounter;
}

internal sealed class LiveCastSource : IDisposable
{
    const long RetryMs=1500, CapturePollMs=50;
    ClientLayout layout=null!;
    readonly PluginContext context;
    readonly LocalCastDetector detector=new();
    readonly ScenePulse pulse=new();
    readonly RemoteIncidentProbe remote;
    readonly Task<ClientLayout?> compatible;
    // Hold one RootWatch while waiting for a playable session. During normal play, zero.
    RootWatch? capture;
    ulong session;
    long nextAttempt,nextCapturePoll;
    LocalCharacterIdentity? detectedCharacter;
    public LocalCharacterIdentity? CurrentCharacter=>detectedCharacter;
    public int CurrentClass=>detectedCharacter?.ClassId??-1;
    public int ActiveWatchCount=>capture==null?0:1;
    public string RemoteStatus=>remote.Status;
    public int SceneGeneration{get;private set;}
    public void ResetRemotePlayback()=>remote.ResetPlayback();
    bool permanentlyBlocked,disposed;
    LocalAction? lastObserved;
    public string Status{get;private set;}="Checking installed client...";
    public string LastAction{get;private set;}="No field action read yet.";
    public int CastCount{get;private set;}
    readonly PartyProbe party;
    public PartyMember[] Members=>party.Members;
    public PartyMember? Resolve(RemoteSkill cast)=>remote.Resolve(cast,party.Members);
    public bool PartyDiagnostics {get;set;}=true;
    public string PartyStatus=>party.Status;
    public LiveCastSource(PluginContext ctx)
    {
        party=new PartyProbe(ctx);context=ctx;remote=new RemoteIncidentProbe(ctx);
        // Give the normal HUD/map plugins priority during initialization.
        nextAttempt=Environment.TickCount64+2000;
        compatible=Task.Run<ClientLayout?>(()=>{
            string? path=Process.GetCurrentProcess().MainModule?.FileName;
            if(string.IsNullOrEmpty(path)||!Path.GetFileName(path).Equals("Epitaph.exe",StringComparison.OrdinalIgnoreCase))return null;
            using var file=new FileStream(path,FileMode.Open,FileAccess.Read,FileShare.ReadWrite|FileShare.Delete);
            return ClientLayout.ForHash(Convert.ToHexString(SHA256.HashData(file)));
        });
    }
    public void Poll(bool enabled,Action<int,int> cast,bool diagnoseRemote=false,Action<RemoteSkill>? remoteCast=null)
    {
        if(disposed||permanentlyBlocked)return;
        if(!diagnoseRemote&&remoteCast==null)remote.Off();
        if(remoteCast==null)remote.ResetPlayback();
        try{
            if(!compatible.IsCompleted){Status="Checking installed client...";return;}
            if(compatible.GetAwaiter().GetResult() is not ClientLayout selected){
                Block("Unsupported Epitaph executable; automatic class detection disabled.");return;
            }
            layout=selected;
            long now=Environment.TickCount64;
            if(session==0){
                CaptureSession(now);
                if(session==0)return;
            }
            if(!TryReadScene(session,out SceneStamp stamp)){
                ForgetSession(now,"Waiting for an active town or field");return;
            }
            PulseState state=pulse.Observe(stamp,now);
            if(pulse.SceneChanged){SceneGeneration++;detector.Reset();lastObserved=null;SetCharacter(null);remote.Reset();party.Clear();}
            if(state==PulseState.Expired){
                ForgetSession(now,"Session stopped updating; waiting for a new character");return;
            }
            if(state!=PulseState.Fresh)return;
            ulong scene=session+(ulong)layout.Scene(stamp.Mode);
            var character=ReadCharacter(scene+(stamp.Mode==SceneStamp.Field?(ulong)SceneStamp.FieldHudOffset:0UL));
            int cls=character?.ClassId??-1;
            LocalAction? sampled=null;
            if(stamp.Mode==SceneStamp.Field&&cls>=0){
                IntPtr actionPtr=new((long)scene+SceneStamp.ActionOffset);
                Span<byte> first=stackalloc byte[LocalAction.Size],second=stackalloc byte[LocalAction.Size];
                if(context.Memory.ReadBytes(actionPtr,first)==first.Length&&context.Memory.ReadBytes(actionPtr,second)==second.Length){
                    LocalAction a=LocalAction.Read(first);
                    if(a==LocalAction.Read(second)&&a.State<=2&&a.Drawn<=2&&a.Act<=63)sampled=a;
                }
            }
            // Verify the selected scene didn't switch while data was read.
            // The tick counter also establishes liveness before any playback.
            if(!TryReadScene(session,out var after)||after!=stamp)return;
            if(CurrentCharacter!=character){detector.Reset();lastObserved=null;remote.Reset();party.Clear();}
            SetCharacter(character);
            if(!PartyDiagnostics)party.Clear();
            if(PartyDiagnostics && character is LocalCharacterIdentity owner)
                party.Poll(scene+(stamp.Mode==SceneStamp.Field?(ulong)SceneStamp.FieldHudOffset:0UL),
                    owner.Id,now,()=>TryReadScene(session,out var check)&&check==stamp);
            Status=cls<0?"Waiting for a valid local character":
                (stamp.Mode==SceneStamp.Town?"Town":"Field")+": class detected; root watch released (0 active watches)";
            if(stamp.Mode!=SceneStamp.Field||cls<0){detector.Reset();return;}
            if(sampled is LocalAction action){
            if(lastObserved!=action){
                lastObserved=action;LastAction=action.ToString();
                if(action.NamedSkill)context.Log.Info("Skill voice local action: "+LastAction);
            }
            if(detector.Observe(scene,action)){
                int mapped=LocalCastDetector.ClassFor(action.SkillId,cls);
                if(enabled&&mapped>=0){CastCount++;cast(action.SkillId,mapped);}
            }
            }
            if(diagnoseRemote||remoteCast!=null)remote.Poll(scene,now,()=>TryReadScene(session,out var check)&&check==stamp,diagnoseRemote,remoteCast);
        }catch(Exception e){Block("Automatic callouts stopped: "+e.Message);context.Log.Error(e,"Local session watch error");}
    }
    void CaptureSession(long now)
    {
        if(capture!=null){
            // Login/character selection may last indefinitely. Do not churn
            // hooks or dispose a watch merely because a hit is not playable.
            // Check the latest capture at a bounded rate and release only when
            // the candidate has a valid town/field scene.
            if(now<nextCapturePoll)return;
            nextCapturePoll=now+CapturePollMs;
            if(capture.Latest(out RootArgs args,out ulong hits)&&hits>0){
                ulong candidate=args.Arg2;
                if(TryReadScene(candidate,out _)){
                    session=candidate;pulse.Reset();
                    ReleaseCapture("captured playable session address");
                    Status="Session captured; waiting for advancing scene tick";
                    return;
                }
            }
            Status="Waiting for a logged-in character (1 session watch armed)";
            return;
        }
        if(now<nextAttempt)return;
        nextAttempt=now+RetryMs;
        if(!context.Memory.Available){Status="Waiting for ChaosGate game memory";return;}
        var mode=context.Memory.RootCapture;
        if(mode==RootCaptureMode.Pending){Status="Waiting for native root capture";return;}
        if(mode==RootCaptureMode.Unavailable){Block("Native root capture unavailable; automatic callouts disabled.");return;}
        IntPtr address=context.Memory.ImageBase+layout.TickRva;
        byte[] Prologue=Convert.FromHexString(layout.Signature);
        Span<byte> signature=stackalloc byte[Prologue.Length];
        if(context.Memory.ReadBytes(address,signature)!=signature.Length||!signature.SequenceEqual(Prologue)){
            Block("Session tick signature differs; automatic class detection disabled.");return;
        }
        RootArmFailure failure=RootArmFailure.None;
        for(int slot=3;slot>=0;slot--){
            capture=context.Memory.ArmRoot(slot,address,out failure);
            if(capture!=null)break;
            if(failure!=RootArmFailure.SlotBusy)break;
        }
        if(capture==null){
            if(failure.IsPermanent()){Block("Root watch unavailable: "+failure);return;}
            Status="Waiting for an available root watch: "+failure;return;
        }
        nextCapturePoll=now;
        Status="Waiting for session (1 session watch armed)";
        context.Log.Info($"Skill voice session root armed at RVA 0x{layout.TickRva:X}; slot="+capture.Slot);
    }
    bool TryReadScene(ulong root,out SceneStamp stamp)
    {
        stamp=default;
        if(root<0x10000||root>0x00007FFFFFFFFFFFUL-(ulong)layout.ModeOffset-8)return false;
        if(!context.Memory.Read<byte>(new IntPtr((long)root+layout.ModeOffset),out byte mode)||mode is not (SceneStamp.Town or SceneStamp.Field))return false;
        long scene=(long)root+layout.Scene(mode);
        if(!context.Memory.Read<uint>(new IntPtr(scene),out uint tag)||!SceneStamp.IsPlayable(mode,tag))return false;
        int counterOffset=layout.Counter(mode);
        if(!context.Memory.Read<ulong>(new IntPtr(scene+counterOffset),out ulong counter))return false;
        if(!context.Memory.Read<byte>(new IntPtr((long)root+layout.ModeOffset),out byte check)||check!=mode||
            !context.Memory.Read<uint>(new IntPtr(scene),out uint tagCheck)||tagCheck!=tag)return false;
        stamp=new(mode,counter);return true;
    }
    LocalCharacterIdentity? ReadCharacter(ulong hud)
    {
        if(hud<0x10000||hud>0x00007FFFFFFFFFFFUL-LocalCharacterClass.OwnIdentityOffset-LocalCharacterClass.IdentitySize)return null;
        IntPtr cls=new((long)hud+LocalCharacterClass.ClassOffset);
        IntPtr identity=new((long)hud+LocalCharacterClass.OwnIdentityOffset);
        Span<byte> own=stackalloc byte[LocalCharacterClass.IdentitySize],check=stackalloc byte[LocalCharacterClass.IdentitySize];
        if(!context.Memory.Read<byte>(cls,out byte first)||
            context.Memory.ReadBytes(identity,own)!=own.Length||
            !context.Memory.Read<byte>(cls,out byte second)||
            context.Memory.ReadBytes(identity,check)!=check.Length||
            first!=second||!own.SequenceEqual(check))return null;
        return LocalCharacterClass.DecodeIdentity(first,own);
    }
    void ReleaseCapture(string reason)
    {
        if(capture==null)return;
        int slot=capture.Slot;capture.Dispose();capture=null;
        context.Log.Info("Skill voice session root released; slot="+slot+"; "+reason+"; 0 active watches");
    }
    void ForgetSession(long now,string reason){
        SceneGeneration++;ReleaseCapture(reason);session=0;pulse.Reset();detector.Reset();remote.Reset();party.Clear();lastObserved=null;SetCharacter(null);
        nextAttempt=now+RetryMs;Status=reason;
    }
    void SetCharacter(LocalCharacterIdentity? value)
    {
        if(detectedCharacter==value)return;
        detectedCharacter=value;
        context.Log.Info("Skill voice character profile changed: "+(value.HasValue?VoiceCatalog.Classes[value.Value.ClassId]:"not logged in / unavailable"));
    }
    void Block(string message){ForgetSession(Environment.TickCount64,message);permanentlyBlocked=true;context.Log.Info(message);}
    public void Dispose(){if(disposed)return;disposed=true;ForgetSession(Environment.TickCount64,"Plugin unloaded");}
}
