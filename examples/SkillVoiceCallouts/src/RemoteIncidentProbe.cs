using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using ChaosGate;

namespace SkillVoiceCallouts;

// Experimental read-only layout for the exact client fingerprint guarded by
// LiveCastSource. Only tag 0x28 at +0x0C was confirmed in live skill tests.
public static class RemoteProbeLayout
{
    public const int AvatarTable=0x7660, IncidentTree=0x7720;
    public const int AvatarStride=0x350, AppearanceOffset=0x320;
    public const int RecordSize=0x110;
    public static bool TrySkill(ReadOnlySpan<byte> record,out uint actor,out ushort skill)
    {
        actor=0;skill=0;
        if(record.Length!=RecordSize||record[0]!=0x28)return false;
        actor=U32(record,0x0C);skill=U16(record,0x40);
        return actor!=0&&skill>=VoiceCatalog.SkillMin&&skill<=VoiceCatalog.SkillMax;
    }
    // These dwords are candidate entity fields in the native incident record;
    // the semantic roles are not established. Only comparisons are reported.
    public static readonly int[] EntityWordOffsets={8,12,16,20,24,28,32,36};
    public static int MatchMask(ReadOnlySpan<byte> record,uint runtimeId){
        if(record.Length!=RecordSize||runtimeId==0)return 0;
        int mask=0;
        for(int i=0;i<EntityWordOffsets.Length;i++)
            if(U32(record,EntityWordOffsets[i])==runtimeId)mask|=1<<i;
        return mask;
    }
    // Remote snapshot updater writes value+0x2D4/0x2D6 when setting
    // animation 0x0D; value+0x334 and +0x336 are separately updated.
    // These are animation/state candidates, not confirmed skill IDs.
    public readonly record struct Motion(ushort State,ushort Code,ushort Param,ushort Animation);
    public static Motion DecodeMotion(ReadOnlySpan<byte> pair,ReadOnlySpan<byte> tail)
        =>new(U16(pair,0),U16(pair,2),U16(tail,0),U16(tail,2));
    public static ulong U64(ReadOnlySpan<byte> b,int i)=>BinaryPrimitives.ReadUInt64LittleEndian(b[i..]);
    public static uint U32(ReadOnlySpan<byte> b,int i)=>BinaryPrimitives.ReadUInt32LittleEndian(b[i..]);
    public static ushort U16(ReadOnlySpan<byte> b,int i)=>BinaryPrimitives.ReadUInt16LittleEndian(b[i..]);
    public static bool Address(ulong a,int n)=>n>0&&a>=0x10000&&a<=0x00007FFFFFFFFFFFUL-(ulong)n;
    public static bool AvatarHeader(ReadOnlySpan<byte> b,out ulong ctrl,out int buckets,out int count)
    {
        ctrl=0;buckets=0;count=0;
        if(b.Length!=32)return false;
        ctrl=U64(b,0);ulong mask=U64(b,8),len=U64(b,24);
        if(mask>=1024||((mask+1)&mask)!=0||len>mask+1||len>128)return false;
        buckets=(int)mask+1;count=(int)len;
        return count==0||Address(ctrl,buckets)&&ctrl>=(ulong)buckets*AvatarStride+0x10000;
    }
    public static bool TreeHeader(ReadOnlySpan<byte> b,out ulong root,out int height,out int count)
    {
        root=0;height=0;count=0;
        if(b.Length!=24)return false;
        root=U64(b,0);ulong h=U64(b,8),len=U64(b,16);
        if(h>4||len>512)return false;
        height=(int)h;count=(int)len;
        return count==0||Address(root,0xC78);
    }
    public static bool Candidate(ReadOnlySpan<byte> b,out uint actor,out byte tag,out ushort code)
    {
        actor=0;tag=0;code=0;
        if(b.Length!=RecordSize||U32(b,8)!=0)return false;
        ulong id=U64(b,0x10);
        if(id==0||id>uint.MaxValue)return false;
        actor=(uint)id;tag=b[0];code=U16(b,0x40);
        return true;
    }
}

public readonly record struct RemoteSkill(ulong Outer,ulong Inner,uint Actor,int ClassId,int Model,int SkillId)
{
    public static bool TryDecode(ReadOnlySpan<byte> record,ulong outer,ulong inner,IReadOnlyDictionary<uint,uint> avatars,out RemoteSkill cast)
    {
        cast=default;
        if(!RemoteProbeLayout.TrySkill(record,out uint actor,out ushort skill)||!avatars.TryGetValue(actor,out uint app))return false;
        int cls=(int)(app&255),model=(int)(app>>24);
        if(!VoiceCatalog.IsSkillForClass(cls,skill)||!RemoteVoiceSelection.ValidModel(cls,model))return false;
        cast=new(outer,inner,actor,cls,model,skill);return true;
    }
}

public static class RemoteVoiceSelection
{
    static readonly int[] ModelCounts={8,10,6,5,6,7};
    static readonly int[] Defaults={0,2,4,8,5,9};
    public static bool ValidModel(int cls,int model)=>cls>=0&&cls<ModelCounts.Length&&model>=0&&model<ModelCounts[cls];
    // Full standard roster supplied by the project owner. A hidden/special
    // Wavemaster model index 6 is accepted by the native layout, but its
    // gender has not been specified among the standard A-F choices.
    public static int Gender(int cls,int model)
    {
        if(!ValidModel(cls,model)||(cls==5&&model==6))return -1;
        return cls switch {
            0 => model>=4?1:0,             // E-H
            1 => model>=6?1:0,             // G-J
            2 => model is 2 or 3 or 5?1:0, // C, D, F
            3 => model>=2?1:0,             // C-E
            4 or 5 => model>=3?1:0,        // D-F
            _ => -1
        };
    }
    public static int VoiceFor(VoiceCatalog catalog,int language,int cls,int model,int skill,bool allowClassFallback)
    {
        if(!ValidModel(cls,model)||!VoiceCatalog.IsSkillForClass(cls,skill))return -1;
        int gender=Gender(cls,model);
        if(gender<0)return allowClassFallback&&catalog.HasClip(language,Defaults[cls],skill)?Defaults[cls]:-1;
        foreach(int voice in catalog.Voices(language,cls))
            if(VoiceCatalog.IsFemaleVoice(voice)==(gender==1)&&catalog.HasClip(language,voice,skill))return voice;
        return -1;
    }
}

// A tree record may be visible over many frames. Baseline queued records on
// enabling / entering a field; remember events across unstable read gaps.
public sealed class RemoteCastTracker
{
    readonly Dictionary<RemoteSkill,long> seen=new();
    bool initialized;
    public void Reset(){seen.Clear();initialized=false;}
    public void Observe(IReadOnlyList<RemoteSkill> casts,long now,Action<RemoteSkill> play)
    {
        var expired=new List<RemoteSkill>();
        foreach(var p in seen)if(now-p.Value>60000)expired.Add(p.Key);
        foreach(var key in expired)seen.Remove(key);
        bool emit=initialized;initialized=true;
        foreach(var cast in casts){
            bool fresh=!seen.ContainsKey(cast);
            if(fresh&&seen.Count>=4096)continue;
            seen[cast]=now;
            if(fresh&&emit)play(cast);
        }
    }
}

internal sealed class RemoteIncidentProbe
{
    readonly PluginContext context;
    readonly Dictionary<uint,int> labels=new();
    readonly Dictionary<uint,uint> seenAppearance=new();
    readonly HashSet<(ulong,ulong,byte,ushort,string)> seenEvents=new();
    readonly Dictionary<uint,RemoteProbeLayout.Motion> seenMotion=new();
    readonly RemoteCastTracker playback=new();
    int playedEvents;
    long nextPoll,nextReport,logWindow;
    int motionLogs,eventLogs,totalEvents,matchedEvents;
    int nodeBudget;
    public string Status{get;private set;}="Off — no remote playback";
    public RemoteIncidentProbe(PluginContext ctx)=>context=ctx;
    public void Reset()
    {
        labels.Clear();seenAppearance.Clear();seenEvents.Clear();seenMotion.Clear();
        playback.Reset();playedEvents=0;
        nextPoll=0;nextReport=0;logWindow=0;motionLogs=eventLogs=totalEvents=matchedEvents=0;Status="Waiting for a field snapshot";
    }
    public void Off(){if(Status!="Off — no remote playback"){Reset();Status="Off — no remote playback";}}
    public void ResetPlayback()=>playback.Reset();
    byte[]? Read(ulong address,int n)
    {
        if(!RemoteProbeLayout.Address(address,n))return null;
        var data=new byte[n];
        return context.Memory.ReadBytes(new IntPtr((long)address),data)==n?data:null;
    }
    // Read each sampled structure twice to reject a change during copying.
    readonly Dictionary<uint,(ulong Address,uint Appearance)> locations=new();
    public PartyMember? Resolve(RemoteSkill cast,PartyMember[] members){
        if(!locations.TryGetValue(cast.Actor,out var entry))return null;
        var bytes=Stable(entry.Address,RemoteProbeLayout.AvatarStride);
        if(bytes==null||RemoteProbeLayout.U32(bytes,0)!=cast.Actor||
            RemoteProbeLayout.U32(bytes,RemoteProbeLayout.AppearanceOffset)!=entry.Appearance)return null;
        int similar=0;
        foreach(var item in locations.Values)
            if((item.Appearance&0xff0000ffu)==(entry.Appearance&0xff0000ffu))similar++;
        return PartyMember.Match(members,bytes,cast.ClassId,cast.Model,similar==1&&locations.Count==members.Length);
    }
    byte[]? Stable(ulong address,int n)
    {
        var a=Read(address,n);if(a==null)return null;
        var b=Read(address,n);
        return b!=null&&a.AsSpan().SequenceEqual(b)?a:null;
    }
    bool Same(ulong address,byte[] data)
    {
        var b=Read(address,data.Length);
        return b!=null&&data.AsSpan().SequenceEqual(b);
    }
    static bool ValidCount(int n)=>n>0&&n<=11;
    bool ReadAvatars(ulong field,out Dictionary<uint,uint> avatars,out Dictionary<uint,RemoteProbeLayout.Motion> motion)
    {
        avatars=new();motion=new();
        locations.Clear();
        ulong addr=field+RemoteProbeLayout.AvatarTable;
        var h=Stable(addr,32);
        if(h==null||!RemoteProbeLayout.AvatarHeader(h,out ulong ctrl,out int buckets,out int count))return false;
        if(count==0)return true;
        var controls=Stable(ctrl,buckets);
        if(controls==null)return false;
        for(int i=0;i<buckets;i++){
            if((controls[i]&0x80)!=0)continue;
            if(avatars.Count>=count)return false;
            ulong bucket=ctrl-(ulong)(i+1)*RemoteProbeLayout.AvatarStride;
            var id=Stable(bucket,4);
            var app=Stable(bucket+RemoteProbeLayout.AppearanceOffset,4);
            if(id==null||app==null)return false;
            uint actor=RemoteProbeLayout.U32(id,0);
            locations[actor]=(bucket,RemoteProbeLayout.U32(app,0));
            if(actor==0||!avatars.TryAdd(actor,RemoteProbeLayout.U32(app,0)))return false;
            var pair=Stable(bucket+0x2E4,4);
            var tail=Stable(bucket+0x344,4);
            if(pair!=null&&tail!=null&&Same(bucket,id))
                motion[actor]=RemoteProbeLayout.DecodeMotion(pair,tail);
        }
        return avatars.Count==count&&Same(addr,h)&&Same(ctrl,controls);
    }
    readonly record struct CandidateEvent(ulong Outer,ulong Inner,byte Tag,ushort Code,string Matches,RemoteSkill? Cast);
    bool WalkInner(ulong root,int height,int count,ulong outer,Dictionary<uint,uint> avatars,List<CandidateEvent> matches,ref int total,HashSet<ulong> visited)
    {
        if(count==0)return true;
        if(nodeBudget--<=0||!visited.Add(root))return false;
        var data=Stable(root,height==0?0xC18:0xC78);
        if(data==null)return false;
        int n=RemoteProbeLayout.U16(data,0xC12);
        if(!ValidCount(n)||total+n>512)return false;
        total+=n;
        for(int i=0;i<n;i++){
            var record=data.AsSpan(i*RemoteProbeLayout.RecordSize,RemoteProbeLayout.RecordSize);
            var relations=new List<string>();
            foreach(var avatar in avatars){
                int mask=RemoteProbeLayout.MatchMask(record,avatar.Key);
                if(mask==0||!labels.TryGetValue(avatar.Key,out int label))continue;
                for(int j=0;j<RemoteProbeLayout.EntityWordOffsets.Length;j++)
                    if((mask&(1<<j))!=0)relations.Add($"+0x{RemoteProbeLayout.EntityWordOffsets[j]:X2}=avatar #{label}");
            }
            ulong inner=RemoteProbeLayout.U64(data,0xBB8+i*8);
            RemoteSkill? cast=RemoteSkill.TryDecode(record,outer,inner,avatars,out var decoded)?decoded:null;
            matches.Add(new(outer,inner,record[0],RemoteProbeLayout.U16(record,0x40),string.Join(", ",relations),cast));
        }
        if(height>0)for(int i=0;i<=n;i++)
            if(!WalkInner(RemoteProbeLayout.U64(data,0xC18+i*8),height-1,count,outer,avatars,matches,ref total,visited))return false;
        return Same(root,data);
    }
    bool WalkOuter(ulong root,int height,int count,Dictionary<uint,uint> avatars,List<CandidateEvent> matches,ref int outerTotal,ref int innerTotal,HashSet<ulong> visited)
    {
        if(count==0)return true;
        if(nodeBudget--<=0||!visited.Add(root))return false;
        var data=Stable(root,height==0?0x170:0x1D0);
        if(data==null)return false;
        int n=RemoteProbeLayout.U16(data,0x16A);
        if(!ValidCount(n)||outerTotal+n>512)return false;
        outerTotal+=n;
        for(int i=0;i<n;i++){
            if(!RemoteProbeLayout.TreeHeader(data.AsSpan(0x60+i*24,24),out ulong child,out int h,out int len))return false;
            int before=innerTotal;
            if(!WalkInner(child,h,len,RemoteProbeLayout.U64(data,8+i*8),avatars,matches,ref innerTotal,visited)||innerTotal-before!=len)return false;
        }
        if(height>0)for(int i=0;i<=n;i++)
            if(!WalkOuter(RemoteProbeLayout.U64(data,0x170+i*8),height-1,count,avatars,matches,ref outerTotal,ref innerTotal,visited))return false;
        return Same(root,data);
    }
    public void Poll(ulong field,long now,Func<bool> validScene,bool diagnostics,Action<RemoteSkill>? play)
    {
        if(play==null)playback.Reset();
        if(now<nextPoll)return;
        nextPoll=now+33;
        if(now-logWindow>=1000){logWindow=now;motionLogs=eventLogs=0;}
        try{
            if(!ReadAvatars(field,out var avatars,out var motion)){Status="Waiting for a stable avatar table";Report(now,diagnostics);return;}
            if(!validScene())return;
            // Only anonymous, per-scene labels and appearance bytes are logged.
            // No names, account IDs, character GUIDs, coordinates or raw addresses.
            if(labels.Count>=512){labels.Clear();seenAppearance.Clear();seenEvents.Clear();seenMotion.Clear();}
            foreach(var a in avatars){
                if(!labels.TryGetValue(a.Key,out int label))labels[a.Key]=label=labels.Count+1;
                if(!seenAppearance.TryGetValue(a.Key,out uint old)||old!=a.Value){
                    seenAppearance[a.Key]=a.Value;
                    if(diagnostics)context.Log.Info($"Remote voice probe: avatar #{label}; appearance bytes {a.Value&255:X2} {(a.Value>>8)&255:X2} {(a.Value>>16)&255:X2} {a.Value>>24:X2}");
                }
            }
            foreach(var a in motion){
                if(!labels.TryGetValue(a.Key,out int label))continue;
                if(seenMotion.TryGetValue(a.Key,out var old)&&old==a.Value)continue;
                seenMotion[a.Key]=a.Value;
                if(diagnostics&&motionLogs++<12)context.Log.Info($"Remote voice probe: avatar #{label}; state={a.Value.State}; action candidate={a.Value.Code}; param={a.Value.Param}; animation={a.Value.Animation} (unverified)");
            }
            ulong addr=field+RemoteProbeLayout.IncidentTree;
            var h=Stable(addr,24);
            if(h==null||!RemoteProbeLayout.TreeHeader(h,out ulong root,out int height,out int count)){
                Status=$"Avatars: {avatars.Count}; incident tree not validated";Report(now,diagnostics);return;
            }
            var matches=new List<CandidateEvent>();
            int outerTotal=0,innerTotal=0;
            nodeBudget=48;
            if(!WalkOuter(root,height,count,avatars,matches,ref outerTotal,ref innerTotal,new())||outerTotal!=count||!Same(addr,h)||!validScene()){
                Status=$"Avatars: {avatars.Count}; unstable/oversize incident snapshot";Report(now,diagnostics);return;
            }
            if(play!=null){
                var casts=new List<RemoteSkill>();
                foreach(var m in matches)if(m.Cast is RemoteSkill cast)casts.Add(cast);
                playback.Observe(casts,now,cast=>{playedEvents++;play(cast);});
            }
            if(diagnostics)foreach(var m in matches){
                if(seenEvents.Count>=4096)break;
                if(!seenEvents.Add((m.Outer,m.Inner,m.Tag,m.Code,m.Matches)))continue;
                totalEvents++;
                if(m.Matches.Length>0)matchedEvents++;
                if(eventLogs++<16)context.Log.Info($"Remote voice probe: incident tag 0x{m.Tag:X2}; candidate code {m.Code}; entity-word matches: {(m.Matches.Length>0?m.Matches:"none")} ({(m.Cast!=null?"eligible remote skill":"unverified")})");
            }
            Status=$"Avatars: {avatars.Count}; incidents now: {innerTotal}; eligible new casts: {playedEvents}; "+(play!=null?"remote playback enabled":"remote playback off")+(diagnostics?$"; captured unique: {totalEvents}; with avatar-word matches: {matchedEvents}":"");
            Report(now,diagnostics);
        }catch{
            Status="Probe read rejected; local callouts unaffected";Report(now,diagnostics);
        }
    }
    void Report(long now,bool diagnostics)
    {
        if(!diagnostics||now<nextReport)return;
        nextReport=now+5000;
        context.Log.Info("Remote voice probe: "+Status);
    }
}


