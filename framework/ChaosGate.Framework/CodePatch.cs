using System.Runtime.InteropServices;

namespace ChaosGate;

/// <summary>A small replacement of client code or read-only data bytes, restored on Dispose and when the plugin unloads.</summary>
public sealed unsafe class CodePatch : IDisposable
{
    private static readonly object Gate = new();
    private static readonly List<CodePatch> Live = new();

    private GameMemory? _owner;
    private readonly byte[] _original, _replacement;
    private readonly bool _code;
    public nint Address { get; }
    public int Length => _original.Length;
    public bool Active { get; private set; }

    private CodePatch(GameMemory owner, nint address, byte[] original, byte[] replacement, bool code)
    {
        _code = code;
        _owner = owner;
        Address = address;
        _original = original;
        _replacement = replacement;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool VirtualProtect(nint address, nuint size, uint protect, out uint old);

    [DllImport("kernel32.dll")]
    private static extern nint GetCurrentProcess();

    [DllImport("kernel32.dll")]
    private static extern bool FlushInstructionCache(nint process, nint address, nuint size);

    private const uint PageExecuteReadWrite = 0x40;
    private const uint PageReadWrite = 0x04;
    private const uint ScnMemExecute = 0x20000000;
    private const uint ScnMemWrite = 0x80000000;
    private const uint ScnInitializedData = 0x40;

    private enum SwapResult { Done, Mismatch, ProtectFailed }

    // Any thread may apply; Gate serialises Apply and Release, and Live rejects overlapping patches.
    internal static CodePatch? Apply(GameMemory owner, nint imageBase, nint address, ReadOnlySpan<byte> original, ReadOnlySpan<byte> replacement)
    {
        var len = original.Length;
        if (imageBase == 0 || len is < 1 or > 8 || replacement.Length != len || original.SequenceEqual(replacement))
            return null;
        var block = address & ~(nint)7;
        var shift = (int)(address - block);
        var kind = SectionOf(imageBase, address, len);
        if (shift + len > 8 || kind == Section.Other || (kind == Section.ReadOnlyData && len > 4))
            return null;
        lock (Gate)
        {
            foreach (var p in Live)
                if (address < p.Address + p.Length && p.Address < address + len)
                    return null;
            var patch = new CodePatch(owner, address, original.ToArray(), replacement.ToArray(), kind == Section.Code);
            var r = Swap(block, shift, patch._original, patch._replacement, patch._code);
            if (r != SwapResult.Done)
            {
                if (r == SwapResult.ProtectFailed)
                    Host.Log($"code patch at 0x{address:X}: VirtualProtect failed ({Marshal.GetLastWin32Error()})");
                return null;
            }
            patch.Active = true;
            Live.Add(patch);
            return patch;
        }
    }

    // One compare-exchange on the aligned qword checks and replaces the bytes in a single step.
    private static SwapResult Swap(nint block, int shift, byte[] from, byte[] to, bool code)
    {
        if (!VirtualProtect(block, 8, code ? PageExecuteReadWrite : PageReadWrite, out var old))
            return SwapResult.ProtectFailed;
        bool ok;
        try
        {
            var cell = (long*)block;
            var current = Volatile.Read(ref *cell);
            var expect = current;
            var next = current;
            var e = (byte*)&expect;
            var n = (byte*)&next;
            for (var i = 0; i < from.Length; i++)
            {
                e[shift + i] = from[i];
                n[shift + i] = to[i];
            }
            ok = current == expect && Interlocked.CompareExchange(ref *cell, next, expect) == expect;
        }
        finally
        {
            if (!VirtualProtect(block, 8, old, out _))
                Host.Log($"code patch at 0x{block:X}: protection not restored ({Marshal.GetLastWin32Error()})");
        }
        if (!ok)
            return SwapResult.Mismatch;
        if (code)
            FlushInstructionCache(GetCurrentProcess(), block, 8);
        return SwapResult.Done;
    }

    private enum Section { Other, Code, ReadOnlyData }

    private static Section SectionOf(nint imageBase, nint address, int len)
    {
        var b = (byte*)imageBase;
        if (*(ushort*)b != 0x5A4D)
            return Section.Other;
        var nt = b + *(int*)(b + 0x3C);
        if (*(uint*)nt != 0x4550)
            return Section.Other;
        int sections = *(ushort*)(nt + 6);
        int optSize = *(ushort*)(nt + 20);
        var sec = nt + 24 + optSize;
        var rva = (long)(address - imageBase);
        // Import, exception, debug, TLS, load config and IAT directories stay untouched.
        var dirs = nt + 24 + 112;
        var dirCount = *(uint*)(nt + 24 + 108);
        foreach (var d in stackalloc[] { 1, 3, 6, 9, 10, 12 })
        {
            if (d >= dirCount)
                continue;
            long dva = *(uint*)(dirs + d * 8), dsize = *(uint*)(dirs + d * 8 + 4);
            if (dsize != 0 && rva < dva + dsize && dva < rva + len)
                return Section.Other;
        }
        for (var i = 0; i < sections; i++, sec += 40)
        {
            long va = *(uint*)(sec + 12);
            long size = *(uint*)(sec + 8);
            if (size == 0)
                size = *(uint*)(sec + 16);
            if (rva >= va && rva + len <= va + size)
            {
                var ch = *(uint*)(sec + 36);
                if ((ch & ScnMemExecute) != 0)
                    return Section.Code;
                var rdata = *(ulong*)sec == 0x61746164722EUL;
                return rdata && (ch & ScnInitializedData) != 0 && (ch & ScnMemWrite) == 0 ? Section.ReadOnlyData : Section.Other;
            }
        }
        return Section.Other;
    }

    /// <summary>Puts the original bytes back. Leaves memory alone when something else changed them since.</summary>
    public void Dispose()
    {
        lock (Gate)
        {
            if (!Active)
                return;
            var block = Address & ~(nint)7;
            var r = Swap(block, (int)(Address - block), _replacement, _original, _code);
            if (r == SwapResult.ProtectFailed)
            {
                Host.Log($"code patch at 0x{Address:X}: VirtualProtect failed ({Marshal.GetLastWin32Error()}), still applied");
                return;
            }
            if (r == SwapResult.Mismatch)
                Host.Log($"code patch at 0x{Address:X}: bytes changed by someone else, not restored");
            Active = false;
            Live.Remove(this);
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
        var p = CodePatch.Apply(this, ImageBaseValue, address, original, replacement);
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
