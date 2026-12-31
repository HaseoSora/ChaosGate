using System;
using System.Linq;
namespace SkillVoiceCallouts;
public sealed record PartyMember(string Key,Guid Id,string Name,int ClassId,int Model)
{
    public string ProfileKey(int language)=>$"{Key}-{ClassId}-{language}";
    public static PartyMember? Match(PartyMember[] members,byte[] avatar,int cls,int model,bool unique){
        PartyMember? exact=null;
        foreach(var m in members){
            if(m.Id==Guid.Empty||avatar.AsSpan().IndexOf(m.Id.ToByteArray())<0)continue;
            if(exact!=null||m.ClassId!=cls)return null;
            exact=m;
        }
        if(exact!=null)return exact;
        if(!unique||members.Any(m=>m.ClassId<0))return null;
        var choices=members.Where(m=>m.ClassId==cls&&m.Model==model).ToArray();
        return choices.Length==1?choices[0]:null;
    }
    public int Assign(VoiceConfig config,int[] choices,out bool changed){
        changed=false;
        string key=ProfileKey(config.Language);
        if(config.PartyVoices.TryGetValue(key,out int voice)&&(voice==-1||choices.Contains(voice)))return voice;
        if(choices.Length==0)return -1;
        changed=true;
        return config.PartyVoices[key]=choices[Random.Shared.Next(choices.Length)];
    }
}
