using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using System.Threading.Tasks;
using System.Threading;
using ChaosGate;

namespace SkillVoiceCallouts;

public sealed class CharacterVoiceProfile
{
    // Silence is character-wide rather than tied to the selected language.
    public bool NoVoice {get;set;}
    public int? EnglishVoice {get;set;}
    public int? JapaneseVoice {get;set;}
    public int? Voice(int language)=>language==1?EnglishVoice:JapaneseVoice;
    public void SetVoice(int language,int voice){
        if(language==1)EnglishVoice=voice;else JapaneseVoice=voice;
        NoVoice=false;
    }
}

public sealed class VoiceConfig
{
    public const int NoVoiceChoice=-1;
    public bool Enabled {get;set;}=true;
    public Dictionary<string,int> PartyVoices {get;set;}=new();
    public bool PartyDiagnostics {get;set;}=true;
    public bool RemoteDiagnostics {get;set;}=false;
    public bool RemoteVoices {get;set;}=false;
    public bool RemoteClassFallback {get;set;}=false;
    public int RemoteVolume {get;set;}=50;
    public int Language {get;set;}=1;
    public int Volume {get;set;}=65;
    // Keep the previous pack path for existing installations that used a
    // custom location. The fixed default location takes priority.
    public string PackPath {get;set;}="";
    public int[] EnglishVoices {get;set;}=new[]{0,2,4,8,5,9};
    public int[] JapaneseVoices {get;set;}=new[]{0,2,4,8,5,9};
    // Old class selections remain the defaults for characters that have not
    // saved a voice of their own. The key is a hash of the HUD identity.
    public Dictionary<string,CharacterVoiceProfile> CharacterVoices {get;set;}=new();
    public void Normalize(){
        Language=Math.Clamp(Language,0,1);Volume=Math.Clamp(Volume,0,100);RemoteVolume=Math.Clamp(RemoteVolume,0,100);
        if(EnglishVoices==null||EnglishVoices.Length!=6)EnglishVoices=new[]{0,2,4,8,5,9};
        if(JapaneseVoices==null||JapaneseVoices.Length!=6)JapaneseVoices=new[]{0,2,4,8,5,9};
        CharacterVoices??=new();PartyVoices??=new();
        PackPath??="";
    }
    [System.Text.Json.Serialization.JsonIgnore]
    public int[] CurrentVoices=>Language==1?EnglishVoices:JapaneseVoices;
    public int VoiceFor(VoiceCatalog catalog,int cls){
        if(cls<0||cls>=VoiceCatalog.Classes.Length)return -1;
        int[] choices=catalog.Voices(Language,cls);
        if(choices.Length==0)return -1;
        int v=CurrentVoices[cls];
        return choices.Contains(v)?v:choices[0];
    }
    public bool IsCharacterMuted(string? key) =>
        key!=null&&CharacterVoices.TryGetValue(key,out var profile)&&profile?.NoVoice==true;
    public int[] CharacterChoices(VoiceCatalog catalog,int cls)=>
        new[]{NoVoiceChoice}.Concat(catalog.Voices(Language,cls)).ToArray();
    public int VoiceForCharacter(VoiceCatalog catalog,int cls,string? key){
        // Never use or save someone else's voice when the local identity is
        // missing or a login/scene transition has not been verified yet.
        if(key==null||cls<0||cls>=VoiceCatalog.Classes.Length)return NoVoiceChoice;
        if(CharacterVoices.TryGetValue(key,out var profile)&&profile!=null){
            if(profile.NoVoice)return NoVoiceChoice;
            if(profile.Voice(Language) is int v&&catalog.Voices(Language,cls).Contains(v))return v;
        }
        return VoiceFor(catalog,cls);
    }
    public bool SetCharacterVoice(VoiceCatalog catalog,int cls,string? key,int voice){
        if(key==null||cls<0||cls>=VoiceCatalog.Classes.Length)return false;
        if(voice!=NoVoiceChoice&&!catalog.Voices(Language,cls).Contains(voice))return false;
        if(!CharacterVoices.TryGetValue(key,out var profile)||profile==null)
            CharacterVoices[key]=profile=new CharacterVoiceProfile();
        if(voice==NoVoiceChoice)profile.NoVoice=true;else profile.SetVoice(Language,voice);
        return true;
    }
}

public sealed class Plugin : IChaosPlugin
{
    PluginContext? context;
    VoiceConfig config=new();
    VoiceCatalog? catalog;
    Task<VoiceCatalog>? loading;
    Task? downloading;
    CancellationTokenSource? downloadCancellation;
    string downloadStatus="";
    readonly VoicePlayer player=new();
    readonly Dictionary<uint,(VoicePlayer Player,long LastUse)> remotePlayers=new();
    int remoteScene=-1;
    string remoteLast="No remote voice played yet.";
    LiveCastSource? live;
    string sourceStatus="Not loaded";
    int selectedSkill=6;
    LocalCharacterIdentity? lastCharacter;
    string? lastProfileKey;
    int LastClass=>lastCharacter?.ClassId??-1;
    bool disposed;
    public bool HasSettings=>true;
    public void Initialize(PluginContext ctx)
    {
        context=ctx;
        try{config=ctx.LoadConfig<VoiceConfig>()??new VoiceConfig();}catch(Exception ex){ctx.Log.Error(ex,"Could not read voice settings");config=new();}
        config.Normalize();
        live=new LiveCastSource(ctx);
        ctx.Update+=Update;
        LoadPack();
        ctx.Log.Info("Skill Voice Callouts 1.0.10 loaded; persistent personal voice profiles and No Voice choice, no root watch during normal play.");
    }
    void Save(){try{context?.SaveConfig(config);}catch(Exception e){context?.Log.Error(e,"Could not save voice settings");}}
    void LoadPack()
    {
        if(loading!=null||downloading!=null||context==null)return;
        player.Stop();StopRemote();catalog?.Dispose();catalog=null;
        string preferred=Path.Combine(context.ConfigDirectory,VoiceCatalog.PackFileName);
        string legacy=Path.Combine(context.ConfigDirectory,VoiceCatalog.LegacyPackFileName);
        string path=File.Exists(preferred)?preferred:File.Exists(config.PackPath)?config.PackPath:File.Exists(legacy)?legacy:preferred;
        if(!File.Exists(path)){
            sourceStatus="Voice pack missing. Place "+VoiceCatalog.PackFileName+" in "+context.ConfigDirectory;
            return;
        }
        sourceStatus="Loading voice pack...";
        loading=Task.Run(()=>VoiceCatalog.FromPack(path));
    }
    void StartDownload()
    {
        if(disposed||context==null||loading!=null||downloading!=null||catalog!=null)return;
        string directory=context.ConfigDirectory;
        downloadCancellation=new CancellationTokenSource();
        var token=downloadCancellation.Token;
        Volatile.Write(ref downloadStatus,"Preparing voice pack download...");
        downloading=Task.Run(()=>VoicePackDownload.DownloadAsync(directory,message=>Volatile.Write(ref downloadStatus,message),token));
    }
    PartyMember[]? assigned;
    int assignedLanguage=-1;
    VoiceCatalog? assignedCatalog;
    void AssignParty(){
        if(live==null||catalog==null||!config.PartyDiagnostics||!config.RemoteVoices||!config.Enabled)return;
        var roster=live.Members;
        if(assigned!=null&&assigned.SequenceEqual(roster)&&assignedLanguage==config.Language&&assignedCatalog==catalog)return;
        assigned=roster;assignedLanguage=config.Language;assignedCatalog=catalog;
        bool dirty=false;
        foreach(var m in roster){
            if(m.ClassId<0)continue;
            var v=m.Assign(config,catalog.Voices(config.Language,m.ClassId),out bool added);
            dirty|=added;
            if(added)context?.Log.Info($"Party voice assigned {VoiceCatalog.Classes[m.ClassId]} / {VoiceCatalog.Names[v]}");
        }
        if(dirty)Save();
    }
    void Update()
    {
        if(disposed)return;
        if(downloading!=null&&downloading.IsCompleted){
            bool installed=false;
            try{
                downloading.GetAwaiter().GetResult();
                Volatile.Write(ref downloadStatus,"Voice pack verified and installed.");
                installed=true;
            }catch(OperationCanceledException){
                sourceStatus=downloadCancellation?.IsCancellationRequested==true?"Voice pack download cancelled.":"Voice pack download timed out.";
                Volatile.Write(ref downloadStatus,sourceStatus);
            }catch(Exception e){
                sourceStatus="Voice pack download failed: "+e.Message;
                Volatile.Write(ref downloadStatus,sourceStatus);
                context?.Log.Error(e,"Voice pack download failed; existing pack unchanged");
            }
            downloading=null;
            downloadCancellation?.Dispose();downloadCancellation=null;
            if(installed)LoadPack();
        }
        if(loading!=null&&loading.IsCompleted){
            try{
                catalog=loading.GetAwaiter().GetResult();
                sourceStatus=$"Voice pack ready ({catalog.ClipCount:N0} recordings)";
                context?.Log.Info(sourceStatus);
                config.PackPath=catalog.Path;FixSelections();Save();
            }catch(Exception e){catalog=null;sourceStatus="Voice pack error: "+e.Message;context?.Log.Error(e,"Failed to load voice pack");}
            loading=null;
        }
        if(live!=null)live.PartyDiagnostics=config.PartyDiagnostics && config.RemoteVoices && config.Enabled;
        live?.Poll(config.Enabled,(skill,cls)=>{ApplyCharacter(live?.CurrentCharacter);PlayCast(skill,cls);},config.RemoteDiagnostics,
            config.Enabled&&config.RemoteVoices&&config.RemoteVolume>0&&catalog!=null?PlayRemote:null);
        ApplyCharacter(live?.CurrentCharacter);
        AssignParty();
        SyncRemoteScene();
    }
    void ApplyCharacter(LocalCharacterIdentity? detected)
    {
        if(lastCharacter!=detected){
            lastCharacter=detected;
            lastProfileKey=detected?.ProfileKey();
            player.Stop();StopRemote();
            FixPreview();
        }
    }
    void SyncRemoteScene(){
        int scene=live?.SceneGeneration??-1;
        if(remoteScene==scene)return;
        remoteScene=scene;StopRemote();remoteLast="No remote voice played in this scene yet.";
    }
    void StopRemote(){foreach(var channel in remotePlayers.Values)channel.Player.Dispose();remotePlayers.Clear();}
    void ResetRemote(){StopRemote();live?.ResetRemotePlayback();}
    void PlayRemote(RemoteSkill cast)
    {
        if(catalog==null||!config.Enabled||!config.RemoteVoices||config.RemoteVolume<=0)return;
        ApplyCharacter(live?.CurrentCharacter);SyncRemoteScene();
        int voice;
        if(config.PartyDiagnostics){
            AssignParty();
            var member=live?.Resolve(cast);
            if(member==null){remoteLast="Skipped cast with no unique party match.";if(config.RemoteDiagnostics)context?.Log.Info(remoteLast);return;}
            if(!config.PartyVoices.TryGetValue(member.ProfileKey(config.Language),out voice)||voice<0||
                voice>=VoiceCatalog.Names.Length||VoiceCatalog.VoiceClass(voice)!=cast.ClassId||
                !catalog.HasClip(config.Language,voice,cast.SkillId)){remoteLast="Party voice muted or clip unavailable.";return;}
        }else voice=RemoteVoiceSelection.VoiceFor(catalog,config.Language,cast.ClassId,cast.Model,cast.SkillId,config.RemoteClassFallback);
        string model=$"{VoiceCatalog.Classes[cast.ClassId]} type {(char)('A'+cast.Model)}";
        if(voice<0){remoteLast=$"Skipped {model}: no verified gender / matching voice.";if(config.RemoteDiagnostics)context?.Log.Info("Remote voice: "+remoteLast);return;}
        if(!remotePlayers.TryGetValue(cast.Actor,out var channel)){
            // Bounded per-avatar channels: one player's cast never cancels the
            // local voice or another player's voice in a normal party.
            if(remotePlayers.Count>=8){var oldest=remotePlayers.OrderBy(p=>p.Value.LastUse).First();oldest.Value.Player.Dispose();remotePlayers.Remove(oldest.Key);}
            channel=(new VoicePlayer(),0);
        }
        remotePlayers[cast.Actor]=(channel.Player,Environment.TickCount64);
        channel.Player.Play(catalog,config.Language,voice,cast.SkillId,config.RemoteVolume);
        remoteLast=$"{model} / {catalog.SkillName(cast.SkillId)} / {VoiceCatalog.VoiceLabel(voice)}"+(config.PartyDiagnostics?" (party)":"");
        context?.Log.Info("Remote voice cast: "+remoteLast);
    }
    void PlayCast(int skill,int cls)
    {
        if(catalog==null||!config.Enabled||LastClass!=cls||!VoiceCatalog.IsSkillForClass(cls,skill))return;
        int voice=config.VoiceForCharacter(catalog,cls,lastProfileKey);
        if(voice<0||!catalog.HasClip(config.Language,voice,skill))return;
        context?.Log.Info($"Skill voice cast: {VoiceCatalog.Classes[cls]} / {catalog.SkillName(skill)} (#{skill})");
        if(config.Volume>0)player.Play(catalog,config.Language,voice,skill,config.Volume);
    }
    void FixSelections()
    {
        if(catalog==null)return;
        for(int c=0;c<6;c++){int v=config.VoiceFor(catalog,c);if(v>=0)config.CurrentVoices[c]=v;}
        FixPreview();
    }
    void FixPreview()
    {
        if(catalog==null||LastClass<0)return;
        int voice=config.VoiceForCharacter(catalog,LastClass,lastProfileKey);
        if(voice>=0&&!catalog.HasClip(config.Language,voice,selectedSkill)){
            int[] skills=catalog.Skills(config.Language,voice);
            selectedSkill=skills.Length>0?skills[0]:6;
        }
    }
    public void Draw(){ }
    public void DrawSettings()
    {
        bool changed=false;
        bool enabled=config.Enabled;
        if(Ui.Checkbox("Enable skill callouts",ref enabled)){config.Enabled=enabled;changed=true;if(!enabled){player.Stop();ResetRemote();}}
        int language=config.Language==1?0:1;
        if(Ui.Combo("Language",ref language,new[]{"English","Japanese"})){
            config.Language=language==0?1:0;FixSelections();player.Stop();ResetRemote();changed=true;
        }
        int volume=config.Volume;
        if(Ui.SliderInt("Voice volume",ref volume,0,100,"%d%%")){config.Volume=volume;changed=true;if(volume==0)player.Stop();}
        Ui.SeparatorText("Character voice");
        int cls=LastClass;
        Ui.TextWrapped(cls>=0?"Detected class: "+VoiceCatalog.Classes[cls]:"Detected class: Waiting for your character");
        if(catalog==null){
            if(downloading!=null){
                Ui.TextWrapped(Volatile.Read(ref downloadStatus));
                if(Ui.Button("Cancel download"))downloadCancellation?.Cancel();
            }else{
                Ui.TextWrapped(sourceStatus);
                if(loading==null){
                    Ui.TextWrapped("Download the lossless English/Japanese voice pack (327.5 MiB). The release is checked against a pinned SHA-256 before installation.");
                    if(Ui.Button("Download voice pack"))StartDownload();
                    Ui.SameLine();
                    if(Ui.Button("Retry voice pack"))LoadPack();
                }
            }
        }else if(cls>=0&&lastProfileKey!=null){
            // No Voice is a choice on every class, independent of the global
            // callout checkbox and other-player audio. A named voice resumes
            // callouts for this character only.
            Ui.TextWrapped("Voice choice is saved for this character.");
            int[] voices=config.CharacterChoices(catalog,cls);
            int voice=config.VoiceForCharacter(catalog,cls,lastProfileKey);
            int vi=Math.Max(0,Array.IndexOf(voices,voice));
            if(Ui.Combo("Voice",ref vi,voices.Select(v=>v==VoiceConfig.NoVoiceChoice?"No Voice":VoiceCatalog.VoiceLabel(v)).ToArray())){
                if(vi>=0&&vi<voices.Length&&config.SetCharacterVoice(catalog,cls,lastProfileKey,voices[vi])){
                    voice=voices[vi];player.Stop();FixPreview();changed=true;
                }
            }
            if(voice>=0){
                int[] skills=catalog.Skills(config.Language,voice);
                if(skills.Length>0){
                    int si=Math.Max(0,Array.IndexOf(skills,selectedSkill));
                    if(Ui.Combo("Skill to preview",ref si,skills.Select(id=>catalog.SkillName(id)).ToArray()))selectedSkill=skills[si];
                    Ui.BeginDisabled(config.Volume==0);
                    if(Ui.Button("Play voice test"))player.Play(catalog,config.Language,voice,skills[si],config.Volume);
                    Ui.EndDisabled();
                    Ui.SameLine();
                    if(Ui.Button("Stop voice test"))player.Stop();
                }
            }else if(config.IsCharacterMuted(lastProfileKey)){
                Ui.TextWrapped("No Voice: local skill and spell callouts for this character are muted in both languages.");
            }else Ui.TextWrapped("No named skill recordings for this class and language.");
        }else Ui.TextWrapped("Enter the game with a character to choose and save a voice for that character.");
        Ui.TextWrapped(live?.Status??"Waiting for game client");
        Ui.TextWrapped(player.Status);
        Ui.SeparatorText("Experimental party voices");
        bool tracking=config.PartyDiagnostics;
        if(Ui.Checkbox("Use saved class voices for party members only",ref tracking)){config.PartyDiagnostics=tracking;ResetRemote();changed=true;}
        if(tracking && config.RemoteVoices){
            Ui.TextWrapped("Random per character and language. Choose any voice in the class. Unmatched casts are skipped.");
            Ui.TextWrapped(live?.PartyStatus??"Waiting for game");
        }
        Ui.SeparatorText("Experimental other-player voices");
        bool remote=config.RemoteVoices;
        if(Ui.Checkbox("Enable other-player skill callouts",ref remote)){config.RemoteVoices=remote;ResetRemote();changed=true;}
        if(config.RemoteVoices){
            int remoteVolume=config.RemoteVolume;
            if(Ui.SliderInt("Other-player voice volume",ref remoteVolume,0,100,"%d%%")){config.RemoteVolume=remoteVolume;changed=true;if(remoteVolume==0)ResetRemote();}
            if(config.PartyDiagnostics && catalog!=null && live!=null){
                foreach(var m in live.Members){
                    if(m.ClassId<0)continue;
                    var key=m.ProfileKey(config.Language);
                    var options=catalog.Voices(config.Language,m.ClassId).Prepend(-1).ToArray();
                    if(!config.PartyVoices.TryGetValue(key,out int selected))continue;
                    int choice=Math.Max(0,Array.IndexOf(options,selected));
                    Ui.TextWrapped(m.Name+" / "+VoiceCatalog.Classes[m.ClassId]);
                    if(Ui.Combo("Voice##party"+key,ref choice,options.Select(v=>v<0?"No Voice":VoiceCatalog.Names[v]).ToArray())){
                        config.PartyVoices[key]=options[choice];changed=true;ResetRemote();
                    }
                }
            }
            if(!config.PartyDiagnostics){
            bool fallback=config.RemoteClassFallback;
            if(Ui.Checkbox("Use class-only voice for unverified models",ref fallback)){config.RemoteClassFallback=fallback;changed=true;}
            Ui.TextWrapped("Standard character types use matching class and gender. Special or unknown models are skipped unless class-only fallback is enabled. Voices are local estimates, not synchronized player preferences.");
            }
            Ui.TextWrapped(remoteLast);
        }
        bool diagnose=config.RemoteDiagnostics;
        if(Ui.Checkbox("Enable remote diagnostics",ref diagnose)){
            config.RemoteDiagnostics=diagnose;changed=true;
        }
        if(config.RemoteDiagnostics||config.RemoteVoices)Ui.TextWrapped(live?.RemoteStatus??"Waiting for field");
        if(changed)Save();
    }
    public void Dispose()
    {
        if(disposed)return;disposed=true;
        if(context!=null)context.Update-=Update;
        if(downloading!=null){
            var cancel=downloadCancellation;cancel?.Cancel();
            _=downloading.ContinueWith(t=>{_ = t.Exception;cancel?.Dispose();},TaskScheduler.Default);
            downloading=null;downloadCancellation=null;
        }else downloadCancellation?.Dispose();
        live?.Dispose();player.Dispose();StopRemote();catalog?.Dispose();catalog=null;
        if(loading!=null){_=loading.ContinueWith(t=>{
            if(t.Status==TaskStatus.RanToCompletion)t.Result.Dispose();else _=t.Exception;
        },TaskScheduler.Default);}
        context=null;
    }
}

