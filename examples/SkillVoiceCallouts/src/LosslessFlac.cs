using System;
using System.Buffers.Binary;
using System.IO;
using System.Numerics;
using System.Security.Cryptography;

namespace SkillVoiceCallouts;

// Managed mono 44.1 kHz / 16-bit FLAC writer and reader for the exact
// subset emitted here: STREAMINFO, fixed-length frames, constant/verbatim,
// fixed predictor and LPC subframes, partitioned Rice residuals.
// Every sample is preserved; STREAMINFO MD5 and frame CRCs detect damage.
public static class LosslessFlac
{
    const int Block=4096, Rate=44100, MaxSamples=Rate*20;
    static readonly int[][] Fixed={Array.Empty<int>(),new[]{1},new[]{2,-1},new[]{3,-3,1},new[]{4,-6,4,-1}};
    static readonly ushort[] CrcTable=MakeCrc16();
    static ushort[] MakeCrc16(){
        var t=new ushort[256];
        for(int i=0;i<256;i++){int v=i<<8;for(int b=0;b<8;b++)v=((v<<1)^((v&0x8000)!=0?0x8005:0))&0xffff;t[i]=(ushort)v;}
        return t;
    }
    static ushort Crc16(ReadOnlySpan<byte> bytes){ushort c=0;foreach(byte b in bytes)c=(ushort)((c<<8)^CrcTable[(c>>8)^b]);return c;}
    static byte Crc8(ReadOnlySpan<byte> bytes){int c=0;foreach(byte b in bytes){c^=b;for(int i=0;i<8;i++)c=((c<<1)^((c&128)!=0?7:0))&255;}return (byte)c;}
    sealed class Writer
    {
        public MemoryStream Stream=new();
        ulong bits;int n;
        public void Put(uint v,int width){
            if(width==0)return;
            bits=(bits<<width)|(v&((1UL<<width)-1));n+=width;
            while(n>=8){n-=8;Stream.WriteByte((byte)(bits>>n));}
            bits&=(1UL<<n)-1;
        }
        public void Signed(int v,int width)=>Put(unchecked((uint)v),width);
        public void Unary(uint q){while(q>=24){Put(0,24);q-=24;}Put(1,(int)q+1);}
        public void Align(){if(n!=0)Put(0,8-n);}
        public void Byte(byte v){if(n!=0)throw new InvalidOperationException("Unaligned write");Stream.WriteByte(v);}
        public void Data(ReadOnlySpan<byte> data){if(n!=0)throw new InvalidOperationException("Unaligned write");Stream.Write(data);}
        public void U16(int v){Byte((byte)(v>>8));Byte((byte)v);}
        public void U24(int v){Byte((byte)(v>>16));Byte((byte)(v>>8));Byte((byte)v);}
        public void U64(ulong v){for(int i=7;i>=0;i--)Byte((byte)(v>>(8*i)));}
        public ReadOnlySpan<byte> Written=>Stream.GetBuffer().AsSpan(0,(int)Stream.Length);
        public byte[] Finish(){Align();return Stream.ToArray();}
    }
    ref struct Reader{
        readonly ReadOnlySpan<byte> data;int bit;
        public Reader(ReadOnlySpan<byte> data){this.data=data;bit=0;}
        public int Position=>bit/8;
        public uint Get(int count){
            if(count<0||count>32||bit>data.Length*8-count)throw new InvalidDataException("Truncated FLAC data.");
            uint v=0;
            while(count>0){int take=Math.Min(count,8-(bit&7));v=(v<<take)|(uint)((data[bit>>3]>>(8-(bit&7)-take))&((1<<take)-1));bit+=take;count-=take;}
            return v;
        }
        public int Signed(int width){uint v=Get(width);return (int)(v<<(32-width))>>(32-width);}
        public uint Unary(){
            uint q=0;
            while(Get(1)==0){if(++q>0x400000)throw new InvalidDataException("Invalid FLAC unary residual.");}
            return q;
        }
        public void Align(){int remain=(-bit)&7;if(remain!=0&&Get(remain)!=0)throw new InvalidDataException("Nonzero FLAC padding.");}
    }
    sealed record Plan(int Type,int Order,int Precision,int Shift,int[] Coeff,uint[] Residual,int Part,int[] Rice,long Cost);
    static uint Fold(int x)=>unchecked((uint)((x<<1)^(x>>31)));
    static int Unfold(uint x)=>(int)(x>>1)^-((int)x&1);
    static int Predict(ReadOnlySpan<int> samples,int index,int[] coeff,int shift){
        long s=0;
        for(int j=0;j<coeff.Length;j++)s+=(long)coeff[j]*samples[index-j-1];
        return checked((int)(s>>shift));
    }
    static Plan Candidate(int[] samples,int type,int[] coeff,int precision,int shift,int depth){
        int n=samples.Length,order=coeff.Length;
        var residual=new uint[n];
        for(int i=order;i<n;i++)residual[i]=Fold(samples[i]-Predict(samples,i,coeff,shift));
        long best=long.MaxValue;int part=0;int[] rice=Array.Empty<int>();
        int maxPart=0;
        while(maxPart<7&&(n%(1<<(maxPart+1)))==0&&(n>>(maxPart+1))>order+8)maxPart++;
        // Detailed partitions capture changes from consonants to vowels and
        // leading/trailing silence. Compare several partition granularities.
        for(int q=maxPart;q>=0;q-=2){
            int count=1<<q,per=n/count;var ks=new int[count];long cost=6;
            for(int p=0;p<count;p++){
                int a=p*per+(p==0?order:0),b=(p+1)*per;long sum=0;
                for(int i=a;i<b;i++)sum+=residual[i];
                uint avg=(uint)(sum/(b-a));
                int k=avg==0?0:Math.Min(14,BitOperations.Log2(avg));
                long min=long.MaxValue;int minK=k;
                for(int test=Math.Max(0,k-1);test<=Math.Min(14,k+1);test++){
                    long c=(long)(b-a)*(test+1);
                    for(int i=a;i<b;i++)c+=residual[i]>>test;
                    if(c<min){min=c;minK=test;}
                }
                ks[p]=minK;cost+=min+4;
            }
            if(cost<best){best=cost;part=q;rice=ks;}
            if(q==1)q=2;
        }
        return new Plan(type,order,precision,shift,coeff,residual,part,rice,
            8+(long)order*depth+(type>=32?9L+(long)order*precision:0)+best);
    }
    static Plan Choose(int[] samples,int depth){
        int n=samples.Length;
        bool constant=true;foreach(int x in samples)if(x!=samples[0]){constant=false;break;}
        if(constant)return new Plan(0,0,0,0,Array.Empty<int>(),Array.Empty<uint>(),0,Array.Empty<int>(),8+depth);
        var best=new Plan(1,0,0,0,Array.Empty<int>(),Array.Empty<uint>(),0,Array.Empty<int>(),8+(long)n*depth);
        for(int order=0;order<=4&&order<n;order++){
            var plan=Candidate(samples,8+order,Fixed[order],0,0,depth);
            if(plan.Cost<best.Cost)best=plan;
        }
        // Autocorrelation Levinson-Durbin. Quantize to FLAC's signed 15-bit
        // LPC coefficients. Compare orders 2 through 32.
        int max=Math.Min(32,n-1);
        var corr=new double[max+1];
        for(int lag=0;lag<=max;lag++){
            long sum=0;
            for(int i=lag;i<n;i++)sum+=(long)samples[i]*samples[i-lag];
            corr[lag]=sum;
        }
        if(corr[0]<=0)return best;
        var ai=new double[max];
        double error=corr[0];
        for(int order=1;order<=max;order++){
            double r=corr[order];
            for(int j=0;j<order-1;j++)r-=ai[j]*corr[order-1-j];
            double reflection=r/error;
            if(!double.IsFinite(reflection)||Math.Abs(reflection)>=.999999)break;
            var next=new double[max];
            for(int j=0;j<order-1;j++)next[j]=ai[j]-reflection*ai[order-2-j];
            next[order-1]=reflection; ai=next;
            error*=1-reflection*reflection;
            if(error<=0)break;
            if(order!=2&&order!=4&&order!=6&&order!=8&&order!=10&&order!=12&&order!=16&&order!=20&&order!=24&&order!=32&&order!=max)continue;
            double peak=0;for(int j=0;j<order;j++)peak=Math.Max(peak,Math.Abs(ai[j]));
            if(peak==0)continue;
            const int precision=15;
            int shift=Math.Clamp((int)Math.Floor(Math.Log2(16382/peak)),0,15);
            var coeff=new int[order];
            double qerror=0;
            for(int j=0;j<order;j++){
                double wanted=ai[j]*(1<<shift)+qerror;
                coeff[j]=Math.Clamp((int)Math.Round(wanted),-16384,16383);
                qerror=wanted-coeff[j];
            }
            var plan=Candidate(samples,32+order-1,coeff,precision,shift,depth);
            if(plan.Cost<best.Cost)best=plan;
        }
        return best;
    }
    static void Frame(Writer output,ReadOnlySpan<byte> pcm,int frame)
    {
        int n=pcm.Length/2;
        var samples=new int[n];
        int or=0;
        for(int i=0;i<n;i++){samples[i]=BinaryPrimitives.ReadInt16LittleEndian(pcm[(2*i)..]);or|=samples[i];}
        int wasted=or==0?0:Math.Min(15,BitOperations.TrailingZeroCount((uint)or));
        if(wasted>0)for(int i=0;i<n;i++)samples[i]>>=wasted;
        int depth=16-wasted;
        var plan=Choose(samples,depth);
        var w=new Writer();
        w.Byte(0xff);w.Byte(0xf8);w.Byte(0x79);w.Byte(0x08);
        if(frame<128)w.Byte((byte)frame);else if(frame<2048){w.Byte((byte)(0xc0|(frame>>6)));w.Byte((byte)(0x80|(frame&63)));}
        else throw new InvalidDataException("Too many FLAC frames.");
        w.U16(n-1);w.Byte(Crc8(w.Written));
        w.Put((uint)plan.Type,7);w.Put((uint)(wasted>0?1:0),1);
        if(wasted>0)w.Unary((uint)(wasted-1));
        if(plan.Type==0)w.Signed(samples[0],depth);
        else if(plan.Type==1){foreach(int s in samples)w.Signed(s,depth);}
        else{
            for(int i=0;i<plan.Order;i++)w.Signed(samples[i],depth);
            if(plan.Type>=32){
                w.Put((uint)(plan.Precision-1),4);w.Signed(plan.Shift,5);
                foreach(int c in plan.Coeff)w.Signed(c,plan.Precision);
            }
            w.Put(0,2);w.Put((uint)plan.Part,4);
            int per=n>>plan.Part;
            for(int p=0;p<plan.Rice.Length;p++){
                int k=plan.Rice[p];w.Put((uint)k,4);
                int start=p*per+(p==0?plan.Order:0);
                int stop=(p+1)*per;
                for(int i=start;i<stop;i++){uint v=plan.Residual[i];w.Unary(v>>k);w.Put(v,k);}
            }
        }
        w.Align();w.U16(Crc16(w.Written));output.Data(w.Written);
    }
    public static byte[] Encode(ReadOnlySpan<byte> pcm)
    {
        if(pcm.Length<2||(pcm.Length&1)!=0||pcm.Length/2>MaxSamples)throw new InvalidDataException("Invalid voice PCM.");
        var w=new Writer();
        w.Data("fLaC"u8);w.Byte(0x80);w.U24(34);
        w.U16(Block);w.U16(Block);w.U24(0);w.U24(0);
        ulong info=((ulong)Rate<<44)|(15UL<<36)|(uint)(pcm.Length/2);
        w.U64(info);w.Data(MD5.HashData(pcm));
        for(int i=0,frame=0;i<pcm.Length;i+=Block*2,frame++)
            Frame(w,pcm.Slice(i,Math.Min(Block*2,pcm.Length-i)),frame);
        return w.Finish();
    }
    public static byte[] Decode(ReadOnlySpan<byte> flac)
    {
        // Only the bounded, exact mono profile generated by this importer.
        if(flac.Length<42||!flac[..4].SequenceEqual("fLaC"u8)||flac[4]!=0x80||
           flac[5]!=0||flac[6]!=0||flac[7]!=34)throw new InvalidDataException("Unsupported voice FLAC metadata.");
        ulong info=BinaryPrimitives.ReadUInt64BigEndian(flac[18..]);
        int count=checked((int)(info&0xfffffffffUL));
        if((info>>44)!=Rate||((info>>41)&7)!=0||((info>>36)&31)!=15||count<1||count>MaxSamples||
            BinaryPrimitives.ReadUInt16BigEndian(flac[8..])!=Block||
            BinaryPrimitives.ReadUInt16BigEndian(flac[10..])!=Block)
            throw new InvalidDataException("Unexpected voice FLAC stream profile.");
        byte[] pcm=new byte[count*2];int cursor=42,done=0,frame=0;
        while(done<count){
            var data=flac[cursor..];var r=new Reader(data);
            if(r.Get(16)!=0xfff8||r.Get(8)!=0x79||r.Get(8)!=0x08)throw new InvalidDataException("Unexpected FLAC frame format.");
            int index=(int)r.Get(8);
            if(index>=128){
                if((index&0xe0)!=0xc0)throw new InvalidDataException("Invalid FLAC frame index.");
                int trail=(int)r.Get(8);if((trail&0xc0)!=0x80)throw new InvalidDataException("Invalid FLAC frame index.");
                index=((index&31)<<6)|(trail&63);
            }
            int n=(int)r.Get(16)+1;
            if(index!=frame||n!=Math.Min(Block,count-done))throw new InvalidDataException("Invalid FLAC frame length.");
            if(Crc8(data[..r.Position])!=r.Get(8))throw new InvalidDataException("FLAC header checksum mismatch.");
            if(r.Get(1)!=0)throw new InvalidDataException("Invalid FLAC subframe.");
            int type=(int)r.Get(6);int wasted=r.Get(1)==0?0:checked((int)r.Unary()+1);
            int depth=16-wasted;
            if(depth<1)throw new InvalidDataException("Invalid FLAC wasted bits.");
            var samples=new int[n];
            if(type==0){Array.Fill(samples,r.Signed(depth));}
            else if(type==1){for(int i=0;i<n;i++)samples[i]=r.Signed(depth);}
            else{
                int order=type is >=8 and <=12?type-8:type>=32?type-31:-1;
                if(order<0||order>=n||order>32)throw new InvalidDataException("Invalid voice FLAC predictor.");
                for(int i=0;i<order;i++)samples[i]=r.Signed(depth);
                int shift=0;int[] coeff;
                if(type>=32){
                    int precision=(int)r.Get(4)+1;shift=r.Signed(5);
                    if(precision>15||shift<0)throw new InvalidDataException("Unsupported voice LPC profile.");
                    coeff=new int[order];for(int i=0;i<order;i++)coeff[i]=r.Signed(precision);
                }else coeff=Fixed[order];
                if(r.Get(2)!=0)throw new InvalidDataException("Unsupported voice Rice method.");
                int part=(int)r.Get(4),per=n>>part;
                if(part>7||per<=order||(per<<part)!=n)throw new InvalidDataException("Invalid FLAC Rice partition.");
                for(int p=0;p<(1<<part);p++){
                    int k=(int)r.Get(4);
                    if(k==15)throw new InvalidDataException("Unsupported voice Rice escape.");
                    for(int i=p*per+(p==0?order:0);i<(p+1)*per;i++){
                        uint q=r.Unary();uint rem=r.Get(k);
                        if(q>(uint.MaxValue>>k))throw new InvalidDataException("Invalid residual.");
                        samples[i]=checked(Predict(samples,i,coeff,shift)+Unfold((q<<k)|rem));
                    }
                }
            }
            r.Align();int end=r.Position;ushort expected=(ushort)r.Get(16);
            if(Crc16(data[..end])!=expected)throw new InvalidDataException("FLAC frame checksum mismatch.");
            for(int i=0;i<n;i++){int s=checked(samples[i]*(1<<wasted));if(s<short.MinValue||s>short.MaxValue)throw new InvalidDataException("Invalid FLAC sample.");BinaryPrimitives.WriteInt16LittleEndian(pcm.AsSpan(2*(done+i)),(short)s);}
            cursor+=r.Position;done+=n;frame++;
        }
        if(cursor!=flac.Length||!MD5.HashData(pcm).AsSpan().SequenceEqual(flac.Slice(26,16)))throw new InvalidDataException("Voice FLAC PCM checksum mismatch.");
        return pcm;
    }
}


