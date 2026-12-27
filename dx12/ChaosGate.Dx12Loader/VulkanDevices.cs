using System;
using System.Runtime.InteropServices;

namespace ChaosGate.Dx12Loader;

// Counts the graphics devices Vulkan offers. Runs in this process because a broken driver can crash its caller.
internal static class VulkanDevices
{
    internal const int Unknown = -1;

    private const int Success = 0, Incomplete = 5, IncompatibleDriver = -9;
    private const int InstanceCreateInfo = 1;
    private const int ErrorModNotFound = 126;
    private const uint SearchSystem32 = 0x800;
    private const uint NoErrorBoxes = 0x3;

    // Without a driver vkCreateInstance answers INCOMPATIBLE_DRIVER. Any other failure says nothing about the devices.
    internal static int Count()
    {
        SetErrorMode(NoErrorBoxes);
        // The environment of this process only: other programs' layers are not needed for the count.
        SetEnvironmentVariableW("VK_LOADER_LAYERS_DISABLE", "~all~");
        var vulkan = LoadLibraryExW("vulkan-1.dll", IntPtr.Zero, SearchSystem32);
        if (vulkan == IntPtr.Zero)
            return Marshal.GetLastWin32Error() == ErrorModNotFound ? 0 : Unknown;
        if (!Get(vulkan, "vkCreateInstance", out CreateInstance create)
            || !Get(vulkan, "vkEnumeratePhysicalDevices", out EnumeratePhysicalDevices enumerate)
            || !Get(vulkan, "vkDestroyInstance", out DestroyInstance destroy))
            return Unknown;
        var info = new InstanceInfo { Type = InstanceCreateInfo };
        var made = create(ref info, IntPtr.Zero, out var instance);
        if (made != Success)
            return made == IncompatibleDriver ? 0 : Unknown;
        uint count = 0;
        var listed = enumerate(instance, ref count, IntPtr.Zero);
        destroy(instance, IntPtr.Zero);
        return listed == Success || listed == Incomplete ? (int)count : Unknown;
    }

    private static bool Get<T>(IntPtr module, string name, out T call) where T : Delegate
    {
        var at = GetProcAddress(module, name);
        call = at == IntPtr.Zero ? null : (T)Marshal.GetDelegateForFunctionPointer(at, typeof(T));
        return call != null;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct InstanceInfo
    {
        public int Type;
        public IntPtr Next;
        public uint Flags;
        public IntPtr Application;
        public uint LayerCount;
        public IntPtr Layers;
        public uint ExtensionCount;
        public IntPtr Extensions;
    }

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate int CreateInstance(ref InstanceInfo info, IntPtr allocator, out IntPtr instance);

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate int EnumeratePhysicalDevices(IntPtr instance, ref uint count, IntPtr devices);

    [UnmanagedFunctionPointer(CallingConvention.Winapi)]
    private delegate void DestroyInstance(IntPtr instance, IntPtr allocator);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr LoadLibraryExW(string name, IntPtr file, uint flags);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, ExactSpelling = true)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);

    [DllImport("kernel32.dll")]
    private static extern uint SetErrorMode(uint mode);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern bool SetEnvironmentVariableW(string name, string value);
}
