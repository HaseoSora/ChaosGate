using System.Buffers.Binary;
using System.IO.Compression;

namespace ChaosGate;

/// <summary>Minimal PNG reader for plugin art: non-interlaced, 8-bit grey/RGB/grey-alpha/RGBA, indexed at 1-8 bits.</summary>
public static class Png
{
    /// <summary>Returns straight-alpha RGBA8 rows, top row first. Throws <see cref="InvalidDataException"/> on anything else,
    /// including a width or height over maxSide (checked before any pixel memory is allocated).</summary>
    public static (int Width, int Height, byte[] Rgba) Decode(ReadOnlySpan<byte> file, int maxSide = 8192)
    {
        ReadOnlySpan<byte> sig = [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A];
        if (file.Length < 8 || !file[..8].SequenceEqual(sig))
            throw new InvalidDataException("not a PNG file");
        int w = 0, h = 0, depth = 0, type = -1;
        byte[]? palette = null, trns = null;
        var key = (Gray: -1, R: -1, G: -1, B: -1);
        using var idat = new MemoryStream();
        var p = 8;
        while (p + 12 <= file.Length)
        {
            var len = BinaryPrimitives.ReadInt32BigEndian(file[p..]);
            if (len < 0 || (long)p + 12 + len > file.Length)
                throw new InvalidDataException("truncated chunk");
            var tag = file.Slice(p + 4, 4);
            var body = file.Slice(p + 8, len);
            if (tag.SequenceEqual("IHDR"u8))
            {
                if (len < 13)
                    throw new InvalidDataException("short IHDR");
                w = BinaryPrimitives.ReadInt32BigEndian(body);
                h = BinaryPrimitives.ReadInt32BigEndian(body[4..]);
                depth = body[8];
                type = body[9];
                if (body[10] != 0 || body[11] != 0 || body[12] != 0)
                    throw new InvalidDataException("interlaced or unknown PNG method");
            }
            else if (tag.SequenceEqual("PLTE"u8))
                palette = body.ToArray();
            else if (tag.SequenceEqual("tRNS"u8))
            {
                trns = body.ToArray();
                if (type == 0 && len >= 2)
                    key.Gray = BinaryPrimitives.ReadUInt16BigEndian(body);
                else if (type == 2 && len >= 6)
                    key = (-1, BinaryPrimitives.ReadUInt16BigEndian(body), BinaryPrimitives.ReadUInt16BigEndian(body[2..]),
                        BinaryPrimitives.ReadUInt16BigEndian(body[4..]));
            }
            else if (tag.SequenceEqual("IDAT"u8))
                idat.Write(body);
            else if (tag.SequenceEqual("IEND"u8))
                break;
            p += 12 + len;
        }
        if (w <= 0 || h <= 0 || w > Math.Min(maxSide, 8192) || h > Math.Min(maxSide, 8192))
            throw new InvalidDataException($"PNG size {w}x{h} is out of range");
        var channels = type switch { 0 => 1, 2 => 3, 3 => 1, 4 => 2, 6 => 4, _ => 0 };
        if (channels == 0 || (type == 3 ? depth is not (1 or 2 or 4 or 8) : depth != 8))
            throw new InvalidDataException($"unsupported PNG colour type {type} at {depth} bits");
        if (type == 3 && palette == null)
            throw new InvalidDataException("indexed PNG without a palette");

        var bitsPerPixel = channels * depth;
        var stride = (w * bitsPerPixel + 7) / 8;
        var bpp = Math.Max(1, bitsPerPixel / 8);
        var raw = new byte[(stride + 1) * h];
        idat.Position = 0;
        using (var z = new ZLibStream(idat, CompressionMode.Decompress))
        {
            var got = 0;
            while (got < raw.Length)
            {
                var n = z.Read(raw, got, raw.Length - got);
                if (n == 0)
                    throw new InvalidDataException("PNG image data is short");
                got += n;
            }
        }

        var rgba = new byte[w * h * 4];
        var prev = new byte[stride];
        var line = new byte[stride];
        for (var y = 0; y < h; y++)
        {
            var o = y * (stride + 1);
            var filter = raw[o];
            Array.Copy(raw, o + 1, line, 0, stride);
            for (var i = 0; i < stride; i++)
            {
                int a = i >= bpp ? line[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
                line[i] = filter switch
                {
                    0 => line[i],
                    1 => (byte)(line[i] + a),
                    2 => (byte)(line[i] + b),
                    3 => (byte)(line[i] + ((a + b) >> 1)),
                    4 => (byte)(line[i] + Paeth(a, b, c)),
                    _ => throw new InvalidDataException("bad PNG filter"),
                };
            }
            var d = y * w * 4;
            for (var x = 0; x < w; x++, d += 4)
            {
                switch (type)
                {
                    case 0:
                        rgba[d] = rgba[d + 1] = rgba[d + 2] = line[x];
                        rgba[d + 3] = line[x] == key.Gray ? (byte)0 : (byte)255;
                        break;
                    case 2:
                        rgba[d] = line[x * 3];
                        rgba[d + 1] = line[x * 3 + 1];
                        rgba[d + 2] = line[x * 3 + 2];
                        rgba[d + 3] = line[x * 3] == key.R && line[x * 3 + 1] == key.G && line[x * 3 + 2] == key.B ? (byte)0 : (byte)255;
                        break;
                    case 3:
                        var bit = x * depth;
                        var index = (line[bit >> 3] >> (8 - depth - (bit & 7))) & ((1 << depth) - 1);
                        if (index * 3 + 2 >= palette!.Length)
                            throw new InvalidDataException("palette index out of range");
                        rgba[d] = palette[index * 3];
                        rgba[d + 1] = palette[index * 3 + 1];
                        rgba[d + 2] = palette[index * 3 + 2];
                        rgba[d + 3] = trns != null && index < trns.Length ? trns[index] : (byte)255;
                        break;
                    case 4:
                        rgba[d] = rgba[d + 1] = rgba[d + 2] = line[x * 2];
                        rgba[d + 3] = line[x * 2 + 1];
                        break;
                    default:
                        Array.Copy(line, x * 4, rgba, d, 4);
                        break;
                }
            }
            (prev, line) = (line, prev);
        }
        return (w, h, rgba);
    }

    private static int Paeth(int a, int b, int c)
    {
        int p = a + b - c, pa = Math.Abs(p - a), pb = Math.Abs(p - b), pc = Math.Abs(p - c);
        return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
    }
}
