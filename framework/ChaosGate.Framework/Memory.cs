using System.Runtime.InteropServices;

namespace ChaosGate;

/// <summary>The Win-x64 integer argument registers captured at a root hit.</summary>
public readonly struct RootArgs
{
    public readonly ulong Arg1, Arg2, Arg3, Arg4, Stack;
    internal RootArgs(ReadOnlySpan<ulong> a) { Arg1 = a[0]; Arg2 = a[1]; Arg3 = a[2]; Arg4 = a[3]; Stack = a[4]; }
}

/// <summary>How roots are captured in this session (API level 16).</summary>
public enum RootCaptureMode
{
    /// <summary>Hardware breakpoints.</summary>
    Breakpoints = 0,
    /// <summary>One-byte entry traps, on systems whose debug registers do not work.</summary>
    Trap = 1,
    /// <summary>Roots cannot be captured on this system.</summary>
    Unavailable = 2,
    /// <summary>Still being decided, for a moment after start.</summary>
    Pending = 3,
}

/// <summary>Why <see cref="GameMemory.ArmRoot(int, nint, out RootArmFailure)"/> returned null (API level 16).</summary>
public enum RootArmFailure
{
    None = 0,
    SlotBusy = 1,
    OutsideImage = 2,
    /// <summary>The address is not a function start the entry trap can use.</summary>
    NotPatchable = 3,
    /// <summary>The capture mode is still being decided, or the module list could not be read; try again shortly.</summary>
    Pending = 4,
    Unavailable = 5,
    NoThreadArmed = 6,
    /// <summary>A code patch covers the address right now.</summary>
    CodePatched = 7,
    /// <summary>The plugin was unloaded or memory services are unavailable.</summary>
    NotAvailable = 8,
}

public static class RootArmFailureExtensions
{
    /// <summary>True when retrying the same address in this session cannot succeed.</summary>
    public static bool IsPermanent(this RootArmFailure f) =>
        f is RootArmFailure.OutsideImage or RootArmFailure.NotPatchable or RootArmFailure.Unavailable or RootArmFailure.NoThreadArmed
            or RootArmFailure.NotAvailable;
}

/// <summary>One armed root, by hardware breakpoint or entry trap. Disposed watches disarm their slot; the manager also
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

/// <summary>Access to the client's memory: guarded reads, signature resolve, small code patches and
/// root capture by hardware breakpoint or entry trap.</summary>
public sealed unsafe partial class GameMemory
{
    private readonly List<RootWatch> _watches = new();
    // Set at unload; later arms and patches (from a plugin's own threads) are undone at once.
    private volatile bool _released;
    private static GameMemory? _live;
    private static long _lastMaintain;

    internal GameMemory(string owner = "")
    {
        _owner = owner;
        ImageBaseValue = (nint)Native.Api->ImageBase();
        _live = this;
    }

    // Plugin name; prefixes the plugin's code cave keys.
    private readonly string _owner;

    /// <summary>Runtime base of the client exe.</summary>
    public nint ImageBase => ImageBaseValue;

    /// <summary>True when the memory services are usable.</summary>
    public bool Available => Native.Api != null && ImageBaseValue != 0;

    private readonly nint ImageBaseValue;

    /// <summary>Runtime address of a preferred-base (0x140...) address.</summary>
    public nint Absolute(long idaAddress) => Available ? (nint)Native.Api->AbsAddress((ulong)idaAddress) : 0;

    /// <summary>Cached AOB resolve of a named signature (hex bytes, ?? wildcards). 0 on no match;
    /// failed patterns are retried at most once per second.</summary>
    public nint Resolve(string id, string pattern)
    {
        if (!Available || id.Length == 0 || pattern.Length == 0)
            return 0;
        var idZ = Utf8.Z(id, stackalloc byte[256], out var idRented);
        var patZ = Utf8.Z(pattern, stackalloc byte[512], out var patRented);
        nint r;
        fixed (byte* i = idZ)
        fixed (byte* p = patZ)
            r = (nint)Native.Api->ResolveSig(i, p);
        Utf8.Return(idRented);
        Utf8.Return(patRented);
        return r;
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

    /// <summary>Interlocked compare-exchange of the aligned u32 at addr (API level 14): stores value when the field holds
    /// expected. observed gets the value found; the exchange happened when it equals expected. False, with observed 0, when
    /// unavailable, after unload, or when refused: unaligned, inside a loaded image, not committed private read-write
    /// memory, or the access faulted.</summary>
    public bool CompareExchange(nint addr, uint value, uint expected, out uint observed)
    {
        observed = 0;
        if (!Available || _released || addr == 0)
            return false;
        uint seen;
        if (Native.Api->MemCompareExchange((ulong)addr, value, expected, &seen) == 0)
            return false;
        observed = seen;
        return true;
    }

    /// <summary>How roots are captured in this session (API level 16).</summary>
    public RootCaptureMode RootCapture => Available ? (RootCaptureMode)Native.Api->RootMode() : RootCaptureMode.Unavailable;

    /// <summary>Arms a root at a function in the client exe, by hardware breakpoint or entry trap. Slots 0-3.
    /// Returns null when the slot is busy or the address is outside the exe.</summary>
    public RootWatch? ArmRoot(int slot, nint address) => ArmRoot(slot, address, out _);

    /// <summary>As <see cref="ArmRoot(int, nint)"/>, with the reason when it returns null (API level 16).
    /// Retry later only when <see cref="RootArmFailureExtensions.IsPermanent"/> is false.</summary>
    public RootWatch? ArmRoot(int slot, nint address, out RootArmFailure why)
    {
        why = RootArmFailure.NotAvailable;
        if (!Available || _released)
            return null;
        if (address == 0)
        {
            why = RootArmFailure.OutsideImage;
            return null;
        }
        uint reason;
        if (Native.Api->RootArmEx(slot, (ulong)address, &reason) == 0)
        {
            why = (RootArmFailure)reason;
            return null;
        }
        why = RootArmFailure.None;
        var w = new RootWatch(this, slot, address);
        lock (_watches)
        {
            if (!_released)
            {
                _watches.Add(w);
                return w;
            }
        }
        w.Dispose();
        return null;
    }

    internal void Forget(RootWatch w)
    {
        lock (_watches) { _watches.Remove(w); }
    }

    /// <summary>Disarms everything this plugin armed; called when the plugin unloads.</summary>
    internal void Release()
    {
        _released = true;
        lock (_watches)
        {
            foreach (var w in _watches.ToArray())
                w.Dispose();
            _watches.Clear();
        }
        ReleasePatches();
    }

    partial void ReleasePatches();

    /// <summary>Arms breakpoints on threads created after the last call; ~1/s from the host.</summary>
    internal static void Maintain()
    {
        if (_live == null || Native.Api == null)
            return;
        var now = Environment.TickCount64;
        if (now - _lastMaintain < 1000)
            return;
        _lastMaintain = now;
        var t = Perf.Now;
        Native.Api->RootMaintain();
        Perf.Maintain.Add(Perf.Now - t);
    }
}
