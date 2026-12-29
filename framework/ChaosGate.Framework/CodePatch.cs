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

    /// <summary>Replaces 1-8 bytes of client code, or 1-4 of its .rdata, in one aligned 8-byte block while they equal
    /// <paramref name="original"/> (API level 8); a code range holds no other instruction start. Null when refused; undone on Dispose and unload.</summary>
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

    // Last applied first, so a patch that depends on an earlier one is gone before it.
    partial void ReleasePatches()
    {
        CodePatch[] patches;
        lock (_patches) { patches = _patches.ToArray(); }
        for (var i = patches.Length - 1; i >= 0; i--)
            patches[i].Dispose();
    }

    /// <summary>Largest code cave, in bytes (API level 18).</summary>
    public const int MaxCodeCave = 4096;

    private const int MaxCaveKey = 63;

    /// <summary>Executable memory within 2 GB of the client exe for a 5-byte jmp from <see cref="PatchCode"/> (API level 18); 0 when refused.
    /// build gets the address, may run 3 times and returns 1 to capacity bytes. Never freed: the same name and bytes reuse it after a reload.</summary>
    public nint WriteCodeCave(string name, int capacity, Func<nint, byte[]> build)
    {
        if (!Available || _released || string.IsNullOrEmpty(name) || capacity is < 1 or > MaxCodeCave)
            return 0;
        var key = $"{_owner}/{name}";
        if (key.Length > MaxCaveKey || key.Any(c => c is < ' ' or > '~'))
        {
            Host.Log($"code cave {key}: name too long or not plain ASCII");
            return 0;
        }
        var keyZ = Utf8.Z(key, stackalloc byte[256], out var rented);
        try
        {
            byte fresh = 0;
            for (var attempt = 0; attempt < 3; attempt++)
            {
                ulong at;
                uint reason;
                fixed (byte* k = keyZ)
                    at = Native.Api->CaveAt(k, (uint)capacity, fresh, &reason);
                if (at == 0)
                {
                    Host.Log($"code cave {key}: " + reason switch
                    {
                        2 => "no free memory within 2 GB of the client image",
                        3 => "the cave arena is full",
                        4 => "too many caves",
                        _ => "refused",
                    });
                    return 0;
                }
                var bytes = build((nint)at);
                if (bytes == null || bytes.Length < 1 || bytes.Length > capacity)
                {
                    Host.Log($"code cave {key}: {bytes?.Length ?? 0} bytes do not fit {capacity}");
                    return 0;
                }
                byte r;
                fixed (byte* k = keyZ)
                fixed (byte* b = bytes)
                    r = Native.Api->CaveWrite(k, at, (uint)capacity, b, (uint)bytes.Length);
                switch (r)
                {
                    case 0:
                        return (nint)at;
                    case 1:
                        fresh = 1;
                        break;
                    case 2:
                        Host.Log($"code cave {key}: VirtualProtect failed");
                        return 0;
                    case 4:
                        Host.Log($"code cave {key}: its page stayed writable, not used");
                        return 0;
                    default:
                        fresh = 0;
                        break;
                }
            }
            Host.Log($"code cave {key}: refused");
            return 0;
        }
        finally
        {
            Utf8.Return(rented);
        }
    }
}
