using System.Numerics;
using System.Security.Cryptography;

namespace ChaosGate;

// Ed25519 after the RFC 8032 section 6 reference code. Not constant time: Sign is for the offline release tool only.
internal static class Ed25519
{
    private static readonly BigInteger P = BigInteger.Pow(2, 255) - 19;
    private static readonly BigInteger Q = BigInteger.Pow(2, 252) + BigInteger.Parse("27742317777372353535851937790883648493");
    private static readonly BigInteger D = Mod(-121665 * Inv(121666));
    private static readonly BigInteger SqrtM1 = BigInteger.ModPow(2, (P - 1) / 4, P);
    private static readonly (BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) G = MakeBase();

    private static BigInteger Mod(BigInteger a)
    {
        var r = a % P;
        return r.Sign < 0 ? r + P : r;
    }

    private static BigInteger Inv(BigInteger a) => BigInteger.ModPow(Mod(a), P - 2, P);

    private static (BigInteger, BigInteger, BigInteger, BigInteger) MakeBase()
    {
        var y = Mod(4 * Inv(5));
        var x = RecoverX(y, 0) ?? throw new InvalidOperationException();
        return (x, y, 1, Mod(x * y));
    }

    private static (BigInteger, BigInteger, BigInteger, BigInteger) Add(
        (BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) p, (BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) q)
    {
        var a = Mod((p.Y - p.X) * (q.Y - q.X));
        var b = Mod((p.Y + p.X) * (q.Y + q.X));
        var c = Mod(2 * p.T * q.T * D);
        var d = Mod(2 * p.Z * q.Z);
        BigInteger e = b - a, f = d - c, g = d + c, h = b + a;
        return (Mod(e * f), Mod(g * h), Mod(f * g), Mod(e * h));
    }

    private static (BigInteger, BigInteger, BigInteger, BigInteger) Mul(BigInteger s, (BigInteger, BigInteger, BigInteger, BigInteger) p)
    {
        (BigInteger, BigInteger, BigInteger, BigInteger) q = (0, 1, 1, 0);
        while (s.Sign > 0)
        {
            if (!s.IsEven)
                q = Add(q, p);
            p = Add(p, p);
            s >>= 1;
        }
        return q;
    }

    private static bool Equal((BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) p, (BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) q) =>
        Mod(p.X * q.Z - q.X * p.Z).IsZero && Mod(p.Y * q.Z - q.Y * p.Z).IsZero;

    private static BigInteger? RecoverX(BigInteger y, int sign)
    {
        if (y >= P)
            return null;
        var x2 = Mod((y * y - 1) * Inv(D * y * y + 1));
        if (x2.IsZero)
            return sign != 0 ? null : BigInteger.Zero;
        var x = BigInteger.ModPow(x2, (P + 3) / 8, P);
        if (!Mod(x * x - x2).IsZero)
            x = Mod(x * SqrtM1);
        if (!Mod(x * x - x2).IsZero)
            return null;
        if ((int)(x & 1) != sign)
            x = P - x;
        return x;
    }

    private static byte[] Compress((BigInteger X, BigInteger Y, BigInteger Z, BigInteger T) p)
    {
        var zi = Inv(p.Z);
        var x = Mod(p.X * zi);
        var y = Mod(p.Y * zi);
        return ToBytes(y | ((x & 1) << 255));
    }

    private static (BigInteger, BigInteger, BigInteger, BigInteger)? Decompress(ReadOnlySpan<byte> s)
    {
        if (s.Length != 32)
            return null;
        var y = FromBytes(s);
        var sign = (int)(y >> 255);
        y &= (BigInteger.One << 255) - 1;
        var x = RecoverX(y, sign);
        if (x is not { } xv)
            return null;
        return (xv, y, 1, Mod(xv * y));
    }

    private static BigInteger FromBytes(ReadOnlySpan<byte> b) => new(b, isUnsigned: true, isBigEndian: false);

    private static byte[] ToBytes(BigInteger v)
    {
        var raw = v.ToByteArray(isUnsigned: true, isBigEndian: false);
        var out32 = new byte[32];
        raw.AsSpan(0, Math.Min(raw.Length, 32)).CopyTo(out32);
        return out32;
    }

    private static BigInteger HashModQ(params byte[][] parts)
    {
        using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA512);
        foreach (var p in parts)
            sha.AppendData(p);
        return FromBytes(sha.GetHashAndReset()) % Q;
    }

    private static (BigInteger A, byte[] Prefix) Expand(ReadOnlySpan<byte> seed)
    {
        if (seed.Length != 32)
            throw new ArgumentException("private key must be 32 bytes");
        var h = SHA512.HashData(seed);
        var a = FromBytes(h.AsSpan(0, 32));
        a &= (BigInteger.One << 254) - 8;
        a |= BigInteger.One << 254;
        return (a, h[32..]);
    }

    public static byte[] PublicKey(ReadOnlySpan<byte> seed) => Compress(Mul(Expand(seed).A, G));

    public static byte[] Sign(ReadOnlySpan<byte> seed, byte[] message)
    {
        var (a, prefix) = Expand(seed);
        var pub = Compress(Mul(a, G));
        var r = HashModQ(prefix, message);
        var rs = Compress(Mul(r, G));
        var h = HashModQ(rs, pub, message);
        var s = (r + h * a) % Q;
        return rs.Concat(ToBytes(s)).ToArray();
    }

    public static bool Verify(ReadOnlySpan<byte> publicKey, byte[] message, ReadOnlySpan<byte> signature)
    {
        if (publicKey.Length != 32 || signature.Length != 64)
            return false;
        if (Decompress(publicKey) is not { } a)
            return false;
        var rs = signature[..32].ToArray();
        if (Decompress(rs) is not { } r)
            return false;
        var s = FromBytes(signature[32..]);
        if (s >= Q)
            return false;
        var h = HashModQ(rs, publicKey.ToArray(), message);
        return Equal(Mul(s, G), Add(r, Mul(h, a)));
    }
}
