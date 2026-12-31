using System;
using System.Text;
using System.Linq;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using System.Collections.Generic;
using System.Text.Json;
using SkillVoiceCallouts;
using ChaosGate;

class Tests
{
    static void Require(bool test,string message){if(!test)throw new Exception(message);}
    static void CharacterIdentityTests()
    {
        Guid a=Guid.Parse("00000001-0002-0003-0004-000000000005");
        Guid b=Guid.Parse("00000001-0002-0003-0004-000000000006");
        byte[] raw=new byte[LocalCharacterClass.IdentitySize];raw[0]=1;a.TryWriteBytes(raw.AsSpan(1));
        var first=LocalCharacterClass.DecodeIdentity(0,raw);
        Require(first.HasValue&&first.Value.Valid&&first.Value.Id==a,"Read own tagged character identity");
        Require(first==LocalCharacterClass.DecodeIdentity(0,raw),"Identity stable on repeated reads");
        string key=first!.Value.ProfileKey()!;
        Require(key.Length==64&&!key.Contains(a.ToString("N"),StringComparison.OrdinalIgnoreCase),"Opaque profile key");
        b.TryWriteBytes(raw.AsSpan(1));
        var second=LocalCharacterClass.DecodeIdentity(0,raw);
        Require(second!=first&&second!.Value.ProfileKey()!=key,"Two characters of the same class have separate keys");
        Require(LocalCharacterClass.DecodeIdentity(1,raw)!.Value.ProfileKey()!=second.Value.ProfileKey(),"Different classes have separate keys");
        raw[0]=0;Require(LocalCharacterClass.DecodeIdentity(0,raw)==null,"Login screen cannot acquire a profile");
        raw[0]=1;Array.Clear(raw,1,16);Require(LocalCharacterClass.DecodeIdentity(0,raw)==null,"Empty player ID rejected");
        Require(LocalCharacterClass.DecodeIdentity(255,raw)==null&&new LocalCharacterIdentity(0,Guid.Empty).ProfileKey()==null,"Invalid identity rejected");
        var migrated=JsonSerializer.Deserialize<VoiceConfig>("{\"Enabled\":true,\"Language\":1,\"EnglishVoices\":[20,2,4,8,5,9],\"JapaneseVoices\":[0,2,4,8,5,9]}")!;
        migrated.Normalize();
        Require(migrated.CharacterVoices.Count==0&&migrated.CurrentVoices[0]==20&&migrated.Enabled,"Legacy class defaults migrate without changing");
        var malformed=JsonSerializer.Deserialize<VoiceConfig>("{\"CharacterVoices\":null}")!;malformed.Normalize();
        Require(malformed.CharacterVoices.Count==0,"Missing/null profile collection is safely initialized");
        Console.WriteLine("PASS: stable own-character identity, same-class alt separation, invalid identity rejection and legacy configuration migration.");
    }
    static void CharacterProfileTests(VoiceCatalog cat)
    {
        var config=new VoiceConfig{RemoteVoices=true,RemoteVolume=50,Enabled=true};
        config.Normalize();
        var keys=new string[6];var altKeys=new string[6];
        for(int cls=0;cls<6;cls++){
            keys[cls]=new LocalCharacterIdentity(cls,new Guid(cls+1,0,0,new byte[8])).ProfileKey()!;
            altKeys[cls]=new LocalCharacterIdentity(cls,new Guid(cls+20,0,0,new byte[8])).ProfileKey()!;
            config.Language=1;
            var choices=config.CharacterChoices(cat,cls);
            Require(choices[0]==VoiceConfig.NoVoiceChoice&&choices.Count(v=>v<0)==1,"Each class includes No Voice exactly once");
            int en=choices.Last();
            Require(config.VoiceForCharacter(cat,cls,keys[cls])==config.VoiceFor(cat,cls),"New character inherits previous class default");
            Require(config.SetCharacterVoice(cat,cls,keys[cls],en),"Named English selection");
            config.Language=0;
            int jp=config.CharacterChoices(cat,cls).Last();
            Require(config.SetCharacterVoice(cat,cls,keys[cls],jp),"Named Japanese selection");
            config.Language=1;
            Require(config.VoiceForCharacter(cat,cls,keys[cls])==en,"Named English preference retained");
            Require(config.SetCharacterVoice(cat,cls,altKeys[cls],VoiceConfig.NoVoiceChoice),"Select No Voice for second character");
            Require(config.IsCharacterMuted(altKeys[cls])&&config.VoiceForCharacter(cat,cls,altKeys[cls])==-1,"Muted alt has no playback voice");
            Require(config.VoiceForCharacter(cat,cls,keys[cls])==en,"Same-class voiced character unaffected by muted alt");
            config.Language=0;
            Require(config.VoiceForCharacter(cat,cls,altKeys[cls])==-1&&config.VoiceForCharacter(cat,cls,keys[cls])==jp,"No Voice applies to both languages while voiced alt keeps its own choice");
            Require(config.VoiceForCharacter(cat,cls,null)==-1&&!config.SetCharacterVoice(cat,cls,null,jp),"No character identity means no playback or save");
            Require(!config.SetCharacterVoice(cat,cls,keys[cls],cat.Voices(0,(cls+1)%6)[0]),"Invalid wrong-class override rejected");
        }
        // Round trip the same JSON schema used by the framework's config.
        var reload=JsonSerializer.Deserialize<VoiceConfig>(JsonSerializer.Serialize(config))!;
        reload.Normalize();
        Require(reload.Enabled&&reload.RemoteVoices&&reload.RemoteVolume==50&&reload.CharacterVoices.Count==12,"Global and remote settings retained; twelve independent character profiles saved");
        foreach(int lang in new[]{1,0}){
            reload.Language=lang;
            for(int cls=0;cls<6;cls++){
                Require(reload.VoiceForCharacter(cat,cls,keys[cls])==cat.Voices(lang,cls).Last(),"Voiced character restores after restart");
                Require(reload.VoiceForCharacter(cat,cls,altKeys[cls])==-1,"No Voice restored after restart and language switch");
            }
        }
        reload.Language=1;
        int bladeVoice=cat.Voices(1,1).Last();
        Require(reload.SetCharacterVoice(cat,1,altKeys[1],bladeVoice)&&reload.VoiceForCharacter(cat,1,altKeys[1])==bladeVoice,"Selecting a named voice unmutes only that character");
        Require(reload.IsCharacterMuted(altKeys[0])&&reload.IsCharacterMuted(altKeys[5]),"Unmuting one character doesn't unmute others");
        Require(reload.EnglishVoices.SequenceEqual(new[]{0,2,4,8,5,9}),"Class defaults not modified by character selections");
        Console.WriteLine("PASS: all six classes include No Voice; independent voices and silence across 12 characters, two languages, JSON reload, and separate remote/global settings.");
    }
    static async Task DownloadTests()
    {
        string directory=Path.Combine(Path.GetTempPath(),"SkillVoiceDownloadTests-"+Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        string dest=Path.Combine(directory,VoiceCatalog.PackFileName);
        byte[] expected=Encoding.UTF8.GetBytes("synthetic download test payload");
        byte[] existing=Encoding.UTF8.GetBytes("existing archive must survive a failed download");
        var sha=System.Security.Cryptography.SHA256.HashData(expected);
        try{
            File.WriteAllBytes(dest,existing);
            foreach(var rejected in new[]{(bytes:expected,length:(long)expected.Length,hash:new byte[32]),
                (bytes:expected,length:(long)expected.Length+1,hash:sha),
                (bytes:expected,length:(long)expected.Length-1,hash:sha)}){
                bool failed=false;
                try{await VoicePackDownload.VerifyAndInstallAsync(new MemoryStream(rejected.bytes),directory,rejected.length,rejected.hash,_=>{},_=>throw new Exception("Invalid payload reached layout validator"),CancellationToken.None);}
                catch(InvalidDataException){failed=true;}
                Require(failed&&File.ReadAllBytes(dest).SequenceEqual(existing)&&!Directory.GetFiles(directory,"*.part").Any(),"Reject invalid/short/oversize download, preserve existing archive");
            }
            bool badLayout=false;
            try{await VoicePackDownload.VerifyAndInstallAsync(new MemoryStream(expected),directory,expected.Length,sha,_=>{},_=>throw new InvalidDataException("Synthetic layout failure"),CancellationToken.None);}
            catch(InvalidDataException){badLayout=true;}
            Require(badLayout&&File.ReadAllBytes(dest).SequenceEqual(existing)&&!Directory.GetFiles(directory,"*.part").Any(),"Reject invalid layout and clean partial");
            bool cancelled=false;
            using(var cancel=new CancellationTokenSource()){
                cancel.Cancel();
                try{await VoicePackDownload.VerifyAndInstallAsync(new MemoryStream(expected),directory,expected.Length,sha,_=>{},_=>{},cancel.Token);}
                catch(OperationCanceledException){cancelled=true;}
            }
            Require(cancelled&&File.ReadAllBytes(dest).SequenceEqual(existing)&&!Directory.GetFiles(directory,"*.part").Any(),"Cancelled download leaves old archive intact");
            bool validated=false;
            await VoicePackDownload.VerifyAndInstallAsync(new MemoryStream(expected),directory,expected.Length,sha,_=>{},p=>{Require(File.ReadAllBytes(p).SequenceEqual(expected),"Validator sees staged bytes");validated=true;},CancellationToken.None);
            Require(validated&&File.ReadAllBytes(dest).SequenceEqual(expected)&&!Directory.GetFiles(directory,"*.part").Any(),"Verified download installed atomically");
            Console.WriteLine("PASS: valid staged installation, SHA mismatch, short/oversize, rejected layout and cancellation; existing archive preserved on failures.");
        }finally{
            // Cleanup only the uniquely created test folder and known files.
            foreach(string path in Directory.GetFiles(directory))File.Delete(path);
            Directory.Delete(directory);
        }
    }
    public static async Task Main(string[] args){
        await DownloadTests();
        CharacterIdentityTests();
        // Real native structure offsets, no live process required here.
        var bytes=new byte[LocalAction.Size];
        System.Buffers.Binary.BinaryPrimitives.WriteUInt32LittleEndian(bytes.AsSpan(0x20),42);
        System.Buffers.Binary.BinaryPrimitives.WriteUInt16LittleEndian(bytes.AsSpan(0x2a),6);
        System.Buffers.Binary.BinaryPrimitives.WriteUInt16LittleEndian(bytes.AsSpan(0x28),2);
        bytes[0x2d]=9;bytes[0x2e]=1;bytes[0x30]=0;
        var a=LocalAction.Read(bytes);
        Require(a.Generation==42&&a.SkillId==6&&a.Flags==2&&a.Act==9&&a.Active,"Native local action decoder");
        var detector=new LocalCastDetector();
        Require(!detector.Observe(123,a),"Must baseline current skill");
        Require(!detector.Observe(123,a with {Act=10}),"Must not replay existing action");
        Require(!detector.Observe(123,a with {Generation=43,State=2}),"Inactive cast must not play");
        Require(detector.Observe(123,a with {Generation=43}),"New executing action must play");
        Require(!detector.Observe(123,a with {Generation=43,Act=10}),"Same generation plays twice");
        Require(detector.Observe(123,a with {Generation=44}),"Consecutive same-skill action missed");
        Require(!detector.Observe(123,a with {Generation=45,SkillId=1}),"Normal attack must not play");
        Require(!detector.Observe(123,a with {Generation=46,SkillId=295}),"Unsupported skill must not play");
        Require(!detector.Observe(456,a),"New field must rebaseline");
        Require(detector.Observe(456,a with {Generation=43,SkillId=150}),"Spell must play");
        // Replay the actual observed Tiger Claws / Ap Corv two-stage records.
        detector.Reset();
        Require(!detector.Observe(123,a with {Generation=1,SkillId=0,Flags=0}),"Idle baseline");
        Require(!detector.Observe(123,a with {Generation=2,SkillId=7,Act=5,Flags=1,State=1}),"Weapon request fired");
        Require(detector.Observe(123,a with {Generation=3,SkillId=7,Act=20,Flags=2,State=0}),"Weapon execution missed");
        Require(!detector.Observe(123,a with {Generation=3,SkillId=7,Act=20,Flags=2,State=1}),"Duplicate weapon phase");
        Require(!detector.Observe(123,a with {Generation=8,SkillId=7,Act=5,Flags=1,State=1}),"Repeat weapon request fired");
        Require(detector.Observe(123,a with {Generation=9,SkillId=7,Act=20,Flags=2,State=0}),"Repeat weapon execution missed");
        Require(!detector.Observe(123,a with {Generation=10,SkillId=181,Act=0,Flags=1,State=0}),"Spell request fired");
        Require(detector.Observe(123,a with {Generation=11,SkillId=181,Act=18,Flags=2,State=0}),"Spell execution missed");
        Require(!detector.Observe(123,a with {Generation=11,SkillId=181,Act=18,Flags=2,State=1}),"Duplicate spell phase");
        Require(!detector.Observe(123,a with {Generation=12,SkillId=181,Act=4,Flags=1,State=0}),"Unconfirmed cast fired");
        Require(!detector.Observe(123,a with {Generation=13,SkillId=0,Flags=0}),"Cancelled cast fired");
        // Castor's live v1.0.1 log: the real cast (act=17) is followed
        // by a different generation (act=0) still carrying execution flags.
        // Merrows Pha is intentionally cast twice with separate requests.
        detector.Reset();
        Require(!detector.Observe(123,a with {Generation=1,SkillId=0,Flags=0,Act=0}),"Idle baseline for extended spells");
        var longSpells=new[]{(request:2u,skill:(ushort)224,requestAct:(byte)5),
            (request:9u,skill:(ushort)224,requestAct:(byte)5),
            (request:15u,skill:(ushort)240,requestAct:(byte)5),
            (request:19u,skill:(ushort)284,requestAct:(byte)0),
            (request:22u,skill:(ushort)208,requestAct:(byte)5)};
        foreach(var cast in longSpells){
            var request=new LocalAction(cast.request,cast.skill,1,cast.requestAct,1,0);
            var execute=request with {Generation=cast.request+1,Flags=2,Act=17};
            var cleanup=execute with {Generation=cast.request+2,Act=0};
            Require(!detector.Observe(123,request),"Extended spell request must not play");
            Require(detector.Observe(123,execute),"Extended spell execution must play");
            Require(!detector.Observe(123,execute),"Repeated execution frame must not play");
            Require(!detector.Observe(123,execute with {State=1}),"Extended spell finishing phase must not play");
            Require(!detector.Observe(123,cleanup),"Extended spell cleanup must not replay");
            Require(!detector.Observe(123,cleanup),"Repeated cleanup frame must not play");
            Require(!detector.Observe(123,cleanup with {State=2}),"Inactive cleanup must not play");
        }
        // If sampling misses the short request, a true nonzero execution
        // still plays even for the same skill immediately after cleanup.
        Require(detector.Observe(123,new LocalAction(25,208,2,17,1,0)),"Same skill execution without observed request missed");
        Require(!detector.Observe(123,new LocalAction(26,208,2,0,1,0)),"Cleanup without observed request replayed");
        Console.WriteLine("PASS: replay of five live Pha/summon casts, no duplicate cleanup callouts; consecutive same-skill casts preserved.");
        for(int c=0;c<6;c++){
            int first=new[]{6,33,60,96,123,150}[c];
            Require(LocalCastDetector.ClassFor(first,c)==c,"Class skill mapping");
            Require(LocalCastDetector.ClassFor(181,c)==c,"Shared spell must use detected class");
            if(c!=0)Require(LocalCastDetector.ClassFor(6,c)==-1,"Foreign weapon skill must not play");
        }
        Require(LocalCastDetector.ClassFor(181,-1)==-1&&LocalCastDetector.ClassFor(6,-1)==-1,"Unknown class must not play");
        detector.Reset();Require(!detector.Observe(456,a),"Reenable mid-cast must baseline");
        Console.WriteLine("PASS: action decoder and replay of observed live weapon/spell request/execute pairs; one callout per confirmed execution.");
        var own=new byte[LocalCharacterClass.IdentitySize];
        Require(LocalCharacterClass.Decode(0,own)==-1,"Logged out default class");
        own[0]=1;
        Require(LocalCharacterClass.Decode(5,own)==-1,"Empty local identity");
        own[16]=12;
        for(byte c=0;c<6;c++)Require(LocalCharacterClass.Decode(c,own)==c,"Native class decoder "+c);
        Require(LocalCharacterClass.Decode(255,own)==-1&&LocalCharacterClass.Decode(6,own)==-1,"Invalid class");
        own[0]=0;Require(LocalCharacterClass.Decode(2,own)==-1,"Logged out stale class");
        Console.WriteLine("PASS: six class IDs, local identity guard, unknown-class and foreign weapon filtering, shared spell class routing.");
        var pulse=new ScenePulse();
        Require(SceneStamp.IsPlayable(SceneStamp.Town,0)&&SceneStamp.IsPlayable(SceneStamp.Field,1),"Playable scene tags");
        Require(!SceneStamp.IsPlayable(SceneStamp.Town,2)&&!SceneStamp.IsPlayable(0,0),"Absent scene or character selection");
        var current=ClientLayout.ForHash(ClientLayout.Update)!;
        var original=ClientLayout.ForHash(ClientLayout.Original)!;
        Require(ClientLayout.ForHash("unknown")==null,"Unknown client must stay disabled");
        Require(original.TickRva==0x4B14C0 && original.Scene(12)==0xEBF0 && original.Counter(11)==0x7020,"Original client");
        Require(current.TickRva==0x4BA5C0 && current.Scene(11)==0x6F50 && current.Counter(11)==0x70A8 && current.ModeOffset==0x210F0,"Updated town");
        Require(current.Scene(12)+SceneStamp.FieldHudOffset==0xED00 && current.Counter(12)==0xB550 && current.Scene(12)+SceneStamp.ActionOffset==0x1A4B8,"Updated field");
        Require(new SceneStamp(SceneStamp.Town,51).HudOffset==0x6F50,"Town HUD offset");
        Require(new SceneStamp(SceneStamp.Field,51).HudOffset==0xEC70,"Field HUD offset");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Town,100),1000)==PulseState.Waiting&&pulse.SceneChanged,"Capture must baseline");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Town,100),1100)==PulseState.Waiting,"Unchanged counter not live");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Town,101),1200)==PulseState.Fresh,"Town tick");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,1),1250)==PulseState.Waiting&&pulse.SceneChanged,"Field transition rebaseline");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,2),1300)==PulseState.Fresh,"Field tick");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,2),2300)==PulseState.Expired,"No further reads once session stale");
        pulse.Reset();
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,99),2400)==PulseState.Waiting,"Reacquire session");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,1),2500)==PulseState.Waiting&&pulse.SceneChanged,"Counter reset");
        Require(pulse.Observe(new SceneStamp(SceneStamp.Field,2),2600)==PulseState.Fresh,"Fresh field after reset");
        Console.WriteLine("PASS: shared-session layout, counter freshness, transitions, stale session expiry and counter reset.");
        var incident=new byte[RemoteProbeLayout.RecordSize];
        incident[0]=37;incident[0x10]=99;incident[0x40]=181;
        Require(RemoteProbeLayout.Candidate(incident,out uint actor,out byte tag,out ushort code)&&actor==99&&tag==37&&code==181,"Candidate decoder");
        incident[8]=1;Require(!RemoteProbeLayout.Candidate(incident,out _,out _,out _),"Nonplayer event excluded");
        incident[8]=0;incident[0x14]=1;Require(!RemoteProbeLayout.Candidate(incident,out _,out _,out _),"Oversize actor excluded");
        Require(!RemoteProbeLayout.Candidate(new byte[4],out _,out _,out _),"Short record excluded");
        var header=new byte[32];
        System.Buffers.Binary.BinaryPrimitives.WriteUInt64LittleEndian(header,0x100000);
        header[8]=7;header[24]=3;
        Require(RemoteProbeLayout.AvatarHeader(header,out _,out int buckets,out int count)&&buckets==8&&count==3,"Avatar table layout");
        header[8]=6;Require(!RemoteProbeLayout.AvatarHeader(header,out _,out _,out _),"Invalid bucket mask");
        var tree=new byte[24];tree[2]=16;tree[8]=2;tree[16]=5;
        Require(RemoteProbeLayout.TreeHeader(tree,out _,out int height,out count)&&height==2&&count==5,"Tree header");
        tree[8]=5;Require(!RemoteProbeLayout.TreeHeader(tree,out _,out _,out _),"Unbounded tree rejected");
        incident=new byte[RemoteProbeLayout.RecordSize];
        System.Buffers.Binary.BinaryPrimitives.WriteUInt32LittleEndian(incident.AsSpan(12),99);
        System.Buffers.Binary.BinaryPrimitives.WriteUInt32LittleEndian(incident.AsSpan(24),99);
        Require(RemoteProbeLayout.MatchMask(incident,99)==((1<<1)|(1<<4)),"Anonymous entity-word comparison");
        Require(RemoteProbeLayout.MatchMask(incident,0)==0&&RemoteProbeLayout.MatchMask(new byte[8],99)==0,"Invalid entity-word comparisons");
        var pair=new byte[]{1,0,42,0};var tail=new byte[]{3,0,13,0};
        Require(RemoteProbeLayout.DecodeMotion(pair,tail)==new RemoteProbeLayout.Motion(1,42,3,13),"Remote motion decoder");
        Require(!new VoiceConfig().RemoteDiagnostics,"Remote diagnostic must be opt-in");
        Console.WriteLine("PASS: remote candidate and table decoders; invalid layout rejection; diagnostic default off.");
        Require(!new VoiceConfig().RemoteVoices&&!new VoiceConfig().RemoteClassFallback,"Remote audio and unverified fallback must be opt-in");
        var avatars=new Dictionary<uint,uint>{{99,0x07040500},{100,0x05040501},{101,0x00070304}};
        incident=new byte[RemoteProbeLayout.RecordSize];incident[0]=0x28;incident[12]=99;incident[0x40]=6;
        Require(RemoteSkill.TryDecode(incident,1000,1,avatars,out var remote)&&remote.ClassId==0&&remote.Model==7&&remote.Actor==99&&remote.SkillId==6,"Confirmed female Twinblade H / Saber Dance layout");
        // Project owner explicitly supplied these female type lists.
        string[] femaleTypes={"EFGH","GHIJ","CDF","CDE","DEF","DEF"};
        int[] typeCounts={8,10,6,5,6,6};
        for(int cls=0;cls<6;cls++)for(int model=0;model<typeCounts[cls];model++){
            Require(RemoteVoiceSelection.ValidModel(cls,model),"Standard model missing");
            Require(RemoteVoiceSelection.Gender(cls,model)==(femaleTypes[cls].Contains((char)('A'+model))?1:0),$"Gender mapping {cls}/{model}");
        }
        Require(RemoteVoiceSelection.Gender(5,6)==-1&&RemoteVoiceSelection.Gender(0,8)==-1&&RemoteVoiceSelection.Gender(-1,0)==-1,"Special/invalid models must not be gender-assigned");
        incident[0]=0x25;Require(!RemoteSkill.TryDecode(incident,1000,2,avatars,out _),"Reject other event types");
        incident[0]=0x28;incident[0x40]=1;Require(!RemoteSkill.TryDecode(incident,1000,2,avatars,out _),"Reject normal attack");
        incident[0x40]=6;incident[12]=102;Require(!RemoteSkill.TryDecode(incident,1000,2,avatars,out _),"Reject local or unknown actor");
        incident[12]=100;Require(!RemoteSkill.TryDecode(incident,1000,2,avatars,out _),"Reject other class's weapon skill");
        incident[0x40]=33;Require(RemoteSkill.TryDecode(incident,1000,2,avatars,out var blade)&&blade.ClassId==1&&blade.Model==5,"Blademaster F class routing");
        incident[12]=101;incident[0x40]=123;Require(RemoteSkill.TryDecode(incident,1000,3,avatars,out var arm)&&arm.ClassId==4&&arm.Model==0,"Long Arm A class routing");
        incident[0x40]=213;Require(RemoteSkill.TryDecode(incident,1000,4,avatars,out var spell)&&spell.SkillId==213,"Shared spell routing through actor class");
        var tracker=new RemoteCastTracker();var heard=new List<RemoteSkill>();
        tracker.Observe(new[]{remote},0,heard.Add);Require(heard.Count==0,"Baseline queued casts");
        tracker.Observe(new[]{remote},33,heard.Add);Require(heard.Count==0,"Do not replay existing record");
        long[] observedTimes={1000,4374,10414,13814};
        for(int i=0;i<4;i++){
            var next=remote with {Inner=(ulong)(10+i)};
            tracker.Observe(new[]{remote,next},observedTimes[i],heard.Add);
            tracker.Observe(new[]{remote,next},observedTimes[i]+33,heard.Add);
        }
        Require(heard.Count==4&&heard.All(c=>c.SkillId==6),"Four separate Saber Dance casts, no repeats");
        tracker.Observe(new[]{blade,arm,spell},14000,heard.Add);Require(heard.Count==7,"Concurrent players and spell supported");
        tracker.Reset();tracker.Observe(new[]{blade,arm},15000,heard.Add);Require(heard.Count==7,"Reenable/scene change baseline");
        // Actual 0.8.44 field test: female Wavemaster F, three BiVak Rom casts.
        avatars[104]=0x05040005;
        incident[12]=104;incident[0x40]=230;
        Require(RemoteSkill.TryDecode(incident,2000,1,avatars,out var wave)&&wave.ClassId==5&&wave.Model==5&&wave.SkillId==230,"Female Wavemaster F / BiVak Rom");
        tracker.Reset();heard.Clear();tracker.Observe(Array.Empty<RemoteSkill>(),0,heard.Add);
        long[] spellTimes={1000,4132,7306};
        for(int i=0;i<spellTimes.Length;i++){
            var next=wave with{Inner=(ulong)(i+1)};
            tracker.Observe(new[]{next},spellTimes[i],heard.Add);
            tracker.Observe(new[]{next},spellTimes[i]+33,heard.Add);
        }
        Require(heard.Count==3&&heard.All(c=>c.SkillId==230),"Three Wavemaster spells, no duplicates");
        Console.WriteLine("PASS: confirmed remote tag and actor field, class and model routing, baseline, four consecutive Saber Dance casts, no duplicate or ordinary attacks.");
        int index=0;
        foreach(var portraitCode in "TBHALW")Require(PartyPortrait.Decode($"xf{portraitCode}1a_bl.ccs")==index++,"Portrait class");
        Require(PartyPortrait.Decode("XFBAI_YL")==1 && PartyPortrait.Decode("XFA6A_BL")==-1 && PartyPortrait.Decode("XFZ1A_BL")==-1 && PartyPortrait.Decode("")==-1,"Portrait bounds");
        var mate=new PartyMember("member1",Guid.NewGuid(),"Member",1,0);
        var twin=mate with { Key="member2",Id=Guid.NewGuid() };
        var prefs=new VoiceConfig();
        int[] pool={1,2,3,6};
        int picked=mate.Assign(prefs,pool,out bool fresh);
        Require(fresh&&Array.IndexOf(pool,picked)>=0,"Class voice");
        prefs=System.Text.Json.JsonSerializer.Deserialize<VoiceConfig>(System.Text.Json.JsonSerializer.Serialize(prefs))!;
        Require(mate.Assign(prefs,pool,out fresh)==picked&&!fresh,"Persistent voice");
        prefs.PartyVoices[mate.ProfileKey(1)]=1;
        Require(mate.Assign(prefs,pool,out fresh)==1&&!fresh,"Manual override");
        prefs.PartyVoices[mate.ProfileKey(1)]=-1;
        Require(mate.Assign(prefs,pool,out fresh)==-1&&!fresh,"Muted");
        Require(twin.Assign(prefs,pool,out fresh)>=0&&fresh,"Independent teammate");
        prefs.Language=0;
        Require(mate.Assign(prefs,pool,out fresh)>=0&&fresh,"Independent language");
        var blank=new byte[128];
        Require(PartyMember.Match(new[]{mate,twin},blank,1,0,true)==null,"Ambiguous");
        Require(PartyMember.Match(new[]{mate},blank,1,0,true)==mate,"Unique appearance");
        Require(PartyMember.Match(new[]{mate},blank,1,0,false)==null,"Unverified");
        twin.Id.ToByteArray().CopyTo(blank,32);
        Require(PartyMember.Match(new[]{mate,twin},blank,1,0,false)==twin,"Exact identity");
        Require(PartyMember.Match(new[]{mate,twin},blank,0,0,true)==null,"Class mismatch");
        Console.WriteLine("PASS party assignments, saved overrides, mute, language and actor matching");

        if(args.Length==1&&args[0]=="--layout-only")return;
        if(args.Length!=2||args[0]!="--pack-only")throw new ArgumentException("Use --pack-only path");
        using(var supplied=File.OpenRead(args[1]))Require(supplied.Length==VoicePackDownload.Size&&Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(supplied))==VoicePackDownload.Sha256,"Release pack pinned size and SHA-256");
        using var cat=VoiceCatalog.FromPack(args[1]);
        CharacterProfileTests(cat);
        for(int lang=0;lang<2;lang++){
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,0,2,7,false)==0,"Kite for confirmed male Twinblade C");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,5,5,230,false)==16,"Mistral for confirmed female Wavemaster F");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,0,7,6,false)==11,"Natsume for confirmed female Twinblade");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,1,5,33,false)==2,"Orca for confirmed male Blademaster");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,4,0,123,false)==5,"Nuke Usagimaru for confirmed male Long Arm");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,5,6,230,false)==-1,"Unknown special gender skipped by default");
            Require(RemoteVoiceSelection.VoiceFor(cat,lang,5,6,230,true)==9,"Explicit class-only fallback");
            for(int c=0;c<6;c++)for(int model=0;model<typeCounts[c];model++){
                var skillIds=Enumerable.Range(VoiceCatalog.SkillMin,VoiceCatalog.SkillMax-VoiceCatalog.SkillMin+1).Where(skill=>VoiceCatalog.IsSkillForClass(c,skill));
                foreach(int skill in skillIds){
                    int v=RemoteVoiceSelection.VoiceFor(cat,lang,c,model,skill,false);
                    Require(v>=0&&VoiceCatalog.VoiceClass(v)==c&&VoiceCatalog.IsFemaleVoice(v)==femaleTypes[c].Contains((char)('A'+model))&&cat.HasClip(lang,v,skill),$"Remote voice mismatch {lang}/{c}/{model}/{skill}");
                }
            }
        }
        Console.WriteLine("PASS: all 41 standard character types; every class-compatible skill in both languages; special model fallback remains opt-in.");
        var config=new VoiceConfig();
        int read=0;long bytesRead=0;
        for(int lang=0;lang<2;lang++){
            config.Language=lang;
            for(int c=0;c<VoiceCatalog.Classes.Length;c++){
                var voices=cat.Voices(lang,c);
                Require(voices.Length>0,"Missing voices");
                Require(voices.Any(v=>VoiceCatalog.VoiceLabel(v).EndsWith("(female)"))&&
                        voices.Any(v=>VoiceCatalog.VoiceLabel(v).EndsWith("(male)")),"Both genders required for class "+c);
                config.CurrentVoices[c]=voices.Last();
                Require(config.VoiceFor(cat,c)==voices.Last(),"Saved voice preference");
                config.CurrentVoices[c]=cat.Voices(lang,(c+1)%6)[0];
                Require(config.VoiceFor(cat,c)==voices[0],"Wrong-class saved preference must fall back");
                foreach(int v in voices){
                    Require(VoiceCatalog.VoiceClass(v)==c,"Foreign voice listed");
                    foreach(int skill in cat.Skills(lang,v)){
                        Require(VoiceCatalog.IsSkillForClass(c,skill),"Foreign skill listed");
                        var pcm=cat.ReadPcm(lang,v,skill);read++;bytesRead+=pcm.Length;
                    }
                }
                Console.WriteLine($"{(lang==1?"EN":"JP")} {VoiceCatalog.Classes[c]}: {string.Join(", ",voices.Select(VoiceCatalog.VoiceLabel))}");
            }
        }
        Require(config.VoiceFor(cat,-1)==-1,"Unknown class has no selectable voice");
        Require(read==VoiceCatalog.ExpectedClipCount&&bytesRead==603833282L,"Pack coverage or decoded byte count");
        Require(cat.SkillName(7)=="Tiger Claws"&&cat.SkillName(181)=="Ap Corv","Skill names");
        Console.WriteLine($"PASS: {read:N0} clips / {bytesRead:N0} PCM bytes, all six classes both languages, both genders, no ISO.");
    }
}
