using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.IO.Compression;
using System.Text.Json;
using System.Buffers.Binary;

namespace SkillVoiceCallouts;

// Playback-only voice catalog. Reads an existing local voice archive.
public sealed class VoiceCatalog : IDisposable
{
    public const int SkillMin = 6, SkillMax = 294, Rate = 44100;
    public static readonly string[] Classes = { "Twin Blade", "Blademaster", "Heavy Blade", "Heavy Axe", "Long Arm", "Wavemaster" };
    public static readonly string[] Names = { "Kite", "Mia", "Orca", "Marlo", "Sanjuro", "Nuke Usagimaru", "Balmung", "Moonstone", "Piros", "Wiseman", "Elk", "Natsume", "Rachel", "Gardenia", "Terajima Ryoko", "BlackRose", "Mistral", "Helba", "Tsukasa", "Subaru", "Sora" };
    static readonly int[] ClassIds = {0,1,1,1,2,4,1,0,3,5,5,0,1,4,3,2,5,5,5,3,0};
    static readonly bool[] Female = {false,true,false,false,false,false,false,false,false,false,false,true,true,true,true,true,true,true,false,true,false};
    readonly string[] skillNames = new string[304];
    readonly string path;
    readonly object archiveLock=new();
    ZipArchive? archive;
    bool disposed;
    readonly ZipArchiveEntry?[,,] packEntries=new ZipArchiveEntry?[2,21,304];
    public const string LegacyPackFileName="Quarantine-Skill-Voices.zip";
    public const string PackFileName="Quarantine-Skill-Voices-Lossless.zip";
    public int PackFormat {get;}
    public const int ExpectedClipCount=6501;
    sealed record PackManifest(int Format, int SampleRate, int Channels, int BitsPerSample, string[] SkillNames);

    public int ClipCount { get; private set; }
    public string Path => path;
    public static int VoiceClass(int voice) => ClassIds[voice];
    public static bool IsFemaleVoice(int voice) => Female[voice];
    public static string VoiceLabel(int voice) => Names[voice] + (Female[voice] ? " (female)" : " (male)");
    public static bool IsSkillForClass(int classId, int id) =>
        classId >= 0 && classId < Classes.Length && id >= SkillMin && id <= SkillMax &&
        (id >= 150 || classId switch {0 => id <= 32, 1 => id >= 33 && id <= 59, 2 => id >= 60 && id <= 95, 3 => id >= 96 && id <= 122, 4 => id >= 123 && id <= 149, _ => false});
    public string SkillName(int id) => id >= 0 && id < skillNames.Length ? skillNames[id] : "Unknown skill";
    public int[] Voices(int language, int classId) => Enumerable.Range(0, Names.Length)
        .Where(v => ClassIds[v] == classId && (language == 1 || v < 18) &&
        Enumerable.Range(SkillMin, SkillMax-SkillMin+1).Any(i => HasClip(language,v,i))).ToArray();
    public int[] Skills(int language, int voice) => Enumerable.Range(SkillMin, SkillMax-SkillMin+1)
        .Where(i => HasClip(language,voice,i)).ToArray();
    public bool HasClip(int language, int voice, int skill) =>
        language is 0 or 1 && voice >= 0 && voice < 21 && skill >= SkillMin && skill <= SkillMax && packEntries[language,voice,skill]!=null;

    static string EntryName(int lang,int voice,int skill,int format) =>
        $"{(lang==1?"English":"Japanese")}/{voice:00}-{Names[voice]}/{skill:000}.{(format==2?"flac":"wav")}";

    // Supports original WAV packs and lossless standard FLAC packs.
    // No archive entries are extracted to arbitrary filesystem paths.
    public static VoiceCatalog FromPack(string packPath)=>new(packPath);
    VoiceCatalog(string packPath)
    {
        path=System.IO.Path.GetFullPath(packPath.Trim().Trim('"'));
        try{
            archive=ZipFile.OpenRead(path);
            var entries=archive.Entries;
            if(entries.Count!=ExpectedClipCount+1)throw new InvalidDataException("Unexpected voice pack entry count.");
            var byName=new Dictionary<string,ZipArchiveEntry>(StringComparer.Ordinal);
            foreach(var entry in entries)
                if(!byName.TryAdd(entry.FullName,entry))throw new InvalidDataException("Duplicate voice pack entry.");
            if(!byName.TryGetValue("manifest.json",out var manifest)||manifest.Length<=0||manifest.Length>65536)
                throw new InvalidDataException("Voice pack manifest is missing or invalid.");
            PackManifest m;
            using(var ms=manifest.Open())
                m=JsonSerializer.Deserialize<PackManifest>(ms)??throw new InvalidDataException("Invalid voice pack manifest.");
            if(m.Format is not (1 or 2)||m.SampleRate!=Rate||m.Channels!=1||m.BitsPerSample!=16||
                m.SkillNames==null||m.SkillNames.Length!=skillNames.Length||
                m.SkillNames[6]!="Saber Dance"||m.SkillNames[1]!="ATTACK"||
                m.SkillNames.Any(n=>string.IsNullOrWhiteSpace(n)||n.Length>=100))
                throw new InvalidDataException("Unrecognized voice pack format or skill table.");
            PackFormat=m.Format;Array.Copy(m.SkillNames,skillNames,skillNames.Length);
            for(int lang=0;lang<2;lang++)for(int v=0;v<Names.Length;v++){
                if(lang==0&&v>=18)continue;
                for(int skill=SkillMin;skill<=SkillMax;skill++){
                    if(!IsSkillForClass(ClassIds[v],skill))continue;
                    if(!byName.TryGetValue(EntryName(lang,v,skill,PackFormat),out var entry))
                        throw new InvalidDataException($"Voice pack missing {EntryName(lang,v,skill,PackFormat)}.");
                    if(PackFormat==1?(entry.Length<=44||entry.Length>44+Rate*2*20||((entry.Length-44)&1)!=0):(entry.Length<=42||entry.Length>Rate*2*20+32768)) throw new InvalidDataException($"Invalid recording length: {entry.FullName}");
                    packEntries[lang,v,skill]=entry;ClipCount++;
                }
            }
            if(ClipCount!=ExpectedClipCount)throw new InvalidDataException("Incorrect skill recording count.");
        }catch{archive?.Dispose();archive=null;throw;}
    }
    static byte[] WaveHeader(int size)
    {
        byte[] h=new byte[44];
        "RIFF"u8.CopyTo(h);BinaryPrimitives.WriteInt32LittleEndian(h.AsSpan(4),size+36);
        "WAVEfmt "u8.CopyTo(h.AsSpan(8));BinaryPrimitives.WriteInt32LittleEndian(h.AsSpan(16),16);
        BinaryPrimitives.WriteInt16LittleEndian(h.AsSpan(20),1);
        BinaryPrimitives.WriteInt16LittleEndian(h.AsSpan(22),1);
        BinaryPrimitives.WriteInt32LittleEndian(h.AsSpan(24),Rate);
        BinaryPrimitives.WriteInt32LittleEndian(h.AsSpan(28),Rate*2);
        BinaryPrimitives.WriteInt16LittleEndian(h.AsSpan(32),2);
        BinaryPrimitives.WriteInt16LittleEndian(h.AsSpan(34),16);
        "data"u8.CopyTo(h.AsSpan(36));BinaryPrimitives.WriteInt32LittleEndian(h.AsSpan(40),size);
        return h;
    }
    byte[] ReadPackPcm(int language,int voice,int skill)
    {
        lock(archiveLock){
            if(disposed||archive==null)throw new ObjectDisposedException(nameof(VoiceCatalog));
            var entry=packEntries[language,voice,skill]??throw new InvalidDataException("Missing voice pack recording.");
            using var s=entry.Open();
            if(PackFormat==2){
                var flac=new byte[checked((int)entry.Length)];s.ReadExactly(flac);
                if(s.ReadByte()!=-1)throw new InvalidDataException("Unexpected additional FLAC data.");
                return LosslessFlac.Decode(flac);
            }
            int length=checked((int)entry.Length-44);
            var header=new byte[44];s.ReadExactly(header);
            if(!header.AsSpan().SequenceEqual(WaveHeader(length)))throw new InvalidDataException("Voice pack WAV header differs from expected PCM format.");
            var pcm=new byte[length];s.ReadExactly(pcm);
            if(s.ReadByte()!=-1)throw new InvalidDataException("Unexpected additional WAV data.");
            return pcm;
        }
    }
    public void Dispose(){lock(archiveLock){if(disposed)return;disposed=true;archive?.Dispose();archive=null;}}
    public byte[] ReadPcm(int language, int voice, int skill)
    {
        if(!HasClip(language,voice,skill)) throw new InvalidOperationException("No individual recording for this voice and skill.");
        return ReadPackPcm(language,voice,skill);
    }
}
