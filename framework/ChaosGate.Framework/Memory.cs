using System.Runtime.InteropServices;
using System.Text;

namespace ChaosGate;

/// <summary>The Win-x64 integer argument registers captured at a root hit.</summary>
public readonly struct RootArgs
{
    public readonly ulong Arg1, Arg2, Arg3, Arg4, Stack;
    internal RootArgs(ReadOnlySpan<ulong> a) { Arg1 = a[0]; Arg2 = a[1]; Arg3 = a[2]; Arg4 = a[3]; Stack = a[4]; }
}

/// <summary>One armed hardware breakpoint. Disposed watches disarm their slot; the manager also
/// releases any watch left behind when a plugin unloads.</summary>
public sealed unsafe class RootWatch : IDisposable
{
    private GameMemory? _owner;
    public int Slot { get; }
    public nint Address { get; }
    internal RootWatch(GameMemory owner, int slot, nint address) { _owner = owner; Slot = slot; Address = address; }

    /// <summary>Latest captured arguments and the hit count. False when the watch is gone.</summary>
    public bool Latest(out RootArgs args, out ulong hits)
    {
        hits = 0;
        args = default;
        if (_disposed || Native.Api == null)
            return false;
        Span<ulong> a = stackalloc ulong[5];
        fixed (ulong* p = a)
        fixed (ulong* h = &hits)
        {
            if (Native.Api->RootLatest(Slot, p, h) == 0)
                return false;
        }
        args = new RootArgs(a);
        return true;
    }

    private bool _disposed;

    public void Dispose()
    {
        if (_disposed)
            return;
        _disposed = true;
        if (Native.Api != null)
            Native.Api->RootDisarm(Slot);
        _owner?.Forget(this);
        _owner = null;
    }
}

/// <summary>Read-only access to the client's memory: guarded reads, signature resolve and
/// hardware-breakpoint root capture.</summary>
public sealed unsafe partial class GameMemory
{
    private readonly List<RootWatch> _watches = new();
    private static GameMemory? _live;
    private static long _lastMaintain;

    internal GameMemory()
    {
        ImageBaseValue = (nint)Native.Api->ImageBase();
        _live = this;
    }

    /// <summary>Runtime base of the client exe.</summary>
    public nint ImageBase => ImageBaseValue;

    /// <summary>True when the memory services are usable (overlay api level 3 or newer).</summary>
    public bool Available => Native.Api != null && Native.Api->Version >= 3 && ImageBaseValue != 0;

    private readonly nint ImageBaseValue;

    /// <summary>Runtime address of a preferred-base (0x140...) address.</summary>
    public nint Absolute(long idaAddress) => Available ? (nint)Native.Api->AbsAddress((ulong)idaAddress) : 0;

    /// <summary>Cached AOB resolve of a named signature (hex bytes, ?? wildcards). 0 on no match;
    /// failed patterns are retried at most once per second.</summary>
    public nint Resolve(string id, string pattern)
    {
        if (!Available || id.Length == 0 || pattern.Length == 0)
            return 0;
        var idBytes = Encoding.UTF8.GetBytes(id + "\0");
        var patBytes = Encoding.UTF8.GetBytes(pattern + "\0");
        fixed (byte* i = idBytes)
        fixed (byte* p = patBytes)
            return (nint)Native.Api->ResolveSig(i, p);
    }

    /// <summary>Guarded struct read; false when the range is not fully readable.</summary>
    public bool Read<T>(nint addr, out T value) where T : unmanaged
    {
        value = default;
        if (!Available)
            return false;
        var size = sizeof(T);
        fixed (T* p = &value)
            return Native.Api->ReadMem((ulong)addr, p, (uint)size) == (uint)size;
    }

    /// <summary>Guarded byte read; returns bytes copied, stopping at unreadable pages.</summary>
    public int ReadBytes(nint addr, Span<byte> dest)
    {
        if (!Available || dest.IsEmpty)
            return 0;
        fixed (byte* p = dest)
            return (int)Native.Api->ReadMem((ulong)addr, p, (uint)dest.Length);
    }

    /// <summary>True when the whole range is readable right now.</summary>
    public bool Probe(nint addr, int len) =>
        Available && len > 0 && Native.Api->ProbeMem((ulong)addr, (uint)len) != 0;

    /// <summary>Arms an execute breakpoint at an address inside the client exe. Slots 0-3.
    /// Returns null when the slot is busy or the address is outside the exe.</summary>
    public RootWatch? ArmRoot(int slot, nint address)
    {
        if (!Available || address == 0)
            return null;
        if (Native.Api->RootArm(slot, (ulong)address) == 0)
            return null;
        var w = new RootWatch(this, slot, address);
        lock (_watches) { _watches.Add(w); }
        return w;
    }

    internal void Forget(RootWatch w)
    {
        lock (_watches) { _watches.Remove(w); }
    }

    /// <summary>Disarms everything this plugin armed; called when the plugin unloads.</summary>
    internal void Release()
    {
        lock (_watches)
        {
            foreach (var w in _watches.ToArray())
                w.Dispose();
            _watches.Clear();
        }
        ReleasePatches();
    }

    partial void ReleasePatches();

    static partial void RestoreAllPatches();

    /// <summary>Arms breakpoints on threads created after the last call; ~1/s from the host.</summary>
    internal static void Maintain()
    {
        if (_live == null || Native.Api == null || Native.Api->Version < 3)
            return;
        var now = Environment.TickCount64;
        if (now - _lastMaintain < 1000)
            return;
        _lastMaintain = now;
        Native.Api->RootMaintain();
    }

    internal static void ShutdownAll()
    {
        RestoreAllPatches();
        if (Native.Api == null || Native.Api->Version < 3)
            return;
        _live = null;
        Native.Api->MemoryShutdown();
    }
}
