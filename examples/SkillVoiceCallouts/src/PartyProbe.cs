using System;
using System.IO;
using System.Text;
using System.Linq;
using System.Collections.Generic;
using System.Security.Cryptography;

using ChaosGate;

namespace SkillVoiceCallouts;

internal sealed class PartyHistory
{
    readonly byte[] key;
    public PartyHistory(string directory)
    {
        Directory.CreateDirectory(directory);
        string secret=Path.Combine(directory,"party-id-test.key");
        if(!File.Exists(secret)){
            using var f=new FileStream(secret,FileMode.CreateNew,FileAccess.Write,FileShare.None);
            f.Write(RandomNumberGenerator.GetBytes(32));
        }
        key=File.ReadAllBytes(secret);
        if(key.Length!=32)throw new InvalidDataException();
    }
    public string Fingerprint(byte kind,ReadOnlySpan<byte> data){
        Span<byte> input=stackalloc byte[data.Length+1];
        input[0]=kind;data.CopyTo(input[1..]);
        return Convert.ToHexString(HMACSHA256.HashData(key,input).AsSpan(0,16));
    }
}

public static class PartyPortrait
{
    public static int Decode(string key){
        key=key.TrimEnd('\0').ToUpperInvariant();
        if(key.EndsWith(".CCS",StringComparison.Ordinal))key=key[..^4];
        if(key.Length!=8 || !key.StartsWith("XF",StringComparison.Ordinal) ||
           key[4] is < 'A' or > 'I' || key[5]!='_' ||
           key[6..] is not ("BL" or "BR" or "GR" or "PP" or "RD" or "YL"))return -1;
        int cls="TBHALW".IndexOf(key[2]);
        int model="123456789A".IndexOf(key[3]);
        return RemoteVoiceSelection.ValidModel(cls,model)?cls:-1;
    }
}

internal sealed class PartyProbe
{
    string? previousClasses;
    readonly SortedDictionary<string,string> classes=new();
    readonly List<PartyMember> sample=new();
    public PartyMember[] Members {get;private set;}=Array.Empty<PartyMember>();
    public void Clear(){pending=null;Members=Array.Empty<PartyMember>();next=0;}
    string PortraitClass(long hud,long row,out int model){
        model=-1;
        if(!Read<byte>(row+48,out var slot)||!Read<long>(hud+8848,out var count)||
           count<=slot||count>8||!Read<long>(hud+8840,out var faces)||!Valid(faces))return "unknown";
        long face=faces+56*slot;
        if(!Read<long>(face+16,out var ptr)||!Valid(ptr)||!Read<long>(face+24,out var size)||size<1||size>16)return "unknown";
        Span<byte> key=stackalloc byte[(int)size];
        if(ctx.Memory.ReadBytes(new IntPtr(ptr),key)!=size)return "unknown";
        int cls=PartyPortrait.Decode(Encoding.ASCII.GetString(key));
        if(cls>=0)model="123456789A".IndexOf(char.ToUpperInvariant((char)key[3]));
        return cls<0?"unknown":VoiceCatalog.Classes[cls];
    }
    readonly PluginContext ctx;
    PartyHistory? history;
    long next;
    string? pending;
    string reason="";
    bool Skip(string why){reason=why;return false;}
    public string Status{get;private set;}="Waiting for a playable scene";
    public PartyProbe(PluginContext context)=>ctx=context;
    bool Read<T>(long a,out T value) where T:unmanaged=>ctx.Memory.Read<T>(new IntPtr(a),out value);
    static bool Valid(long p)=>p>=65536 && p<0x00007FFFFFFFF000L;
    public void Poll(ulong address,Guid self,long now,Func<bool> stable){
        if(now<next)return;
        next=now+1000;
        try{
            history??=new PartyHistory(ctx.ConfigDirectory);
            long h=checked((long)address);
            var members=new Dictionary<string,string>();
            Members=Array.Empty<PartyMember>();sample.Clear();classes.Clear();reason="Scene changed while sampling";
            if(!Read(h,self,members)||!stable()){
                pending=null;Status=reason;return;
            }
            // Require two consistent samples, independent of slot order.
            string token=string.Join("",members.OrderBy(x=>x.Key).Select(x=>x.Key+x.Value));
            string summary=string.Join(", ",classes.Select(x=>x.Key[..8]+" "+x.Value));
            bool confirmed=previousClasses==summary;
            previousClasses=summary;
            token+=string.Join(",",sample.OrderBy(m=>m.Key).Select(m=>m.Model));
            if(token!=pending){pending=token;Status="Confirming party roster";return;}
            if(confirmed)Members=sample.ToArray();
            Status=Members.Length==0?"Waiting for party members":$"Party teammates detected: {Members.Length}";
        }catch(Exception ex){
            next=now+30000;pending=null;Status="Party detection paused: "+ex.GetType().Name;
        }
    }
    bool Read(long hud,Guid self,Dictionary<string,string> result){
        if(!Valid(hud)||self==Guid.Empty||!Read<long>(hud+5544,out var count)||count<0||count>8)return Skip("Invalid member count or HUD unavailable");
        if(count==0)return true;
        if(!Read<long>(hud+5536,out var rows)||!Valid(rows))return Skip($"Roster of {count}: missing rows");
        if(
           !Read<long>(hud+3672,out var capacity)||capacity<count)return Skip($"Roster of {count}: identity capacity invalid");
        if(
           !Read<long>(hud+3680,out var ids)||!Valid(ids)||
           !Read<long>(hud+3688,out var length)||length!=count)return Skip($"Roster of {count}: identity list missing or different length");
        bool foundSelf=false;
        Span<byte> buffer=stackalloc byte[64];
        var seen=new HashSet<Guid>();
        for(int i=0;i<count;i++){
            long row=rows+56*i,record=ids+168*i;
            if(!Read<Guid>(record+24,out var id)||id==Guid.Empty||!seen.Add(id))return Skip($"Roster of {count}: missing or duplicate ID at slot {i}");
            if(id==self){foundSelf=true;continue;}
            // Compare roster identities even when the presence flag is zero.
            if(
               !Read<long>(row,out var cap)||!Read<long>(row+8,out var ptr)||!Valid(ptr)||
               !Read<long>(row+16,out var size)||size<1||size>64||size>cap)return Skip($"Roster of {count}: invalid name record at slot {i}");
            var name=buffer[..(int)size];
            if(ctx.Memory.ReadBytes(new IntPtr(ptr),name)!=size||name.Contains((byte)0))return Skip($"Roster of {count}: unavailable name at slot {i}");
            var fingerprint=history!.Fingerprint(1,name);
            classes[fingerprint]=PortraitClass(hud,row,out int model);
            sample.Add(new PartyMember(history.Fingerprint(2,id.ToByteArray()),id,Encoding.UTF8.GetString(name),Array.IndexOf(VoiceCatalog.Classes,classes[fingerprint]),model));
            if(!result.TryAdd(fingerprint,history.Fingerprint(2,id.ToByteArray())))return Skip("Duplicate name fingerprint");
        }
        if(!foundSelf)return Skip($"Roster of {count}: local identity absent");
        return Read<long>(hud+5544,out var n)&&n==count &&
            Read<long>(hud+5536,out var r)&&r==rows && Read<long>(hud+3680,out var p)&&p==ids;
    }
}
