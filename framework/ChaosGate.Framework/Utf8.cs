using System.Buffers;
using System.Text;

namespace ChaosGate;

// NUL-terminated UTF-8 for native calls without a new array per call.
internal static class Utf8
{
    public const int StackBytes = 1024;

    // Encodes into buffer when it fits, else into a pooled array the caller hands to Return.
    public static Span<byte> Z(string s, Span<byte> buffer, out byte[]? rented)
    {
        rented = null;
        var max = Encoding.UTF8.GetMaxByteCount(s.Length) + 1;
        if (max > buffer.Length)
            buffer = rented = ArrayPool<byte>.Shared.Rent(max);
        var n = Encoding.UTF8.GetBytes(s, buffer);
        buffer[n] = 0;
        return buffer[..(n + 1)];
    }

    public static void Return(byte[]? rented)
    {
        if (rented != null)
            ArrayPool<byte>.Shared.Return(rented);
    }
}
