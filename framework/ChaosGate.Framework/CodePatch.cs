namespace ChaosGate;

/// <summary>A small replacement of client code or read-only data bytes, restored on Dispose and when the plugin unloads.</summary>
public sealed unsafe class CodePatch : IDisposable
{
    // Serialises Apply and Dispose for Active; the overlay owns the byte rules, the live ranges and the write lock.
    private static readonly object Gate = new();

    private GameMemory? _owner;
    private readonly byte[] _original, _replacement;
    public nint Address { get; }
    public int Length => _original.Length;
    public bool Active { get; private set; }

    private CodePatch(GameMemory owner, nint address, byte[] original, byte[] replacement)
    {
        _owner = owner;
        Address = address;
        _original = original;
        _replacement = replacement;
    }

    private enum SwapResult { Done = 0, Mismatch = 1, ProtectFailed = 2, Refused = 3 }

    internal static CodePatch? Apply(GameMemory owner, nint address, ReadOnlySpan<byte> original, ReadOnlySpan<byte> replacement)
    {
        var len = original.Length;
        if (len is < 1 or > 8 || replacement.Length != len || original.SequenceEqual(replacement))
            return null;
        lock (Gate)
        {
            var patch = new CodePatch(owner, address, original.ToArray(), replacement.ToArray());
            var r = Swap(address, patch._original, patch._replacement, false);
            if (r != SwapResult.Done)
            {
                if (r == SwapResult.Refused)
                    Host.Log($"code patch at 0x{address:X}: refused");
                return null;
            }
            patch.Active = true;
            return patch;
        }
    }

    private static SwapResult Swap(nint address, byte[] from, byte[] to, bool restore)
    {
        fixed (byte* f = from)
        fixed (byte* t = to)
            return (SwapResult)Native.Api->CodeSwap((ulong)address, (uint)from.Length, f, t, restore ? (byte)1 : (byte)0);
    }

    /// <summary>Puts the original bytes back. Leaves memory alone when something else changed them since.</summary>
    public void Dispose()
    {
        lock (Gate)
        {
            if (!Active)
                return;
            var r = Swap(Address, _replacement, _original, true);
            if (r == SwapResult.ProtectFailed)
            {
                Host.Log($"code patch at 0x{Address:X}: VirtualProtect failed, still applied");
                return;
            }
            if (r == SwapResult.Mismatch)
                Host.Log($"code patch at 0x{Address:X}: bytes changed by someone else, not restored");
            if (r == SwapResult.Refused)
                Host.Log($"code patch at 0x{Address:X}: restore refused");
            Active = false;
        }
        _owner?.Forget(this);
        _owner = null;
    }
}

public sealed unsafe partial class GameMemory
{
    private readonly List<CodePatch> _patches = new();

    /// <summary>Replaces 1-8 bytes of client code, or 1-4 bytes of its .rdata, inside one aligned 8-byte block,
    /// only while they still equal <paramref name="original"/>. In code the range must not hold an instruction
    /// start other than its first byte. Null when refused. Restored on Dispose and when the plugin unloads.</summary>
    public CodePatch? PatchCode(nint address, ReadOnlySpan<byte> original, ReadOnlySpan<byte> replacement)
    {
        if (!Available || address == 0)
            return null;
        var p = CodePatch.Apply(this, address, original, replacement);
        if (p == null)
            return null;
        lock (_patches)
        {
            if (!_released)
            {
                _patches.Add(p);
                return p;
            }
        }
        p.Dispose();
        return null;
    }

    internal void Forget(CodePatch p)
    {
        lock (_patches) { _patches.Remove(p); }
    }

    partial void ReleasePatches()
    {
        CodePatch[] patches;
        lock (_patches) { patches = _patches.ToArray(); }
        foreach (var p in patches)
            p.Dispose();
    }
}
