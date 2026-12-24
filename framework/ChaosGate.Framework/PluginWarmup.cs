using System.Collections.Concurrent;
using System.Reflection;
using System.Runtime.CompilerServices;

namespace ChaosGate;

// Compiles a plugin's methods on workers before its first call, so the render thread does not stop to do it.
// PrepareMethod runs none of the plugin's code, static constructors included.
internal static class PluginWarmup
{
    private const BindingFlags Declared = BindingFlags.DeclaredOnly | BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;

    // Shared by every plugin, so a start with many of them leaves cores for the game.
    private static readonly TaskScheduler Workers =
        new ConcurrentExclusiveSchedulerPair(TaskScheduler.Default, Math.Clamp(Environment.ProcessorCount / 2, 1, 4)).ConcurrentScheduler;

    public static Task<T> Run<T>(Func<T> work) => Task.Factory.StartNew(work, CancellationToken.None, TaskCreationOptions.DenyChildAttach, Workers);

    public static void Compile(Assembly plugin)
    {
        var methods = new List<MethodBase>();
        Type?[] types;
        try { types = plugin.GetTypes(); }
        catch (ReflectionTypeLoadException ex) { types = ex.Types; }
        foreach (var t in types)
        {
            // A type that needs a missing library is skipped; the plugin may never use it.
            try
            {
                if (t == null || t.ContainsGenericParameters || typeof(Delegate).IsAssignableFrom(t))
                    continue;
                methods.AddRange(t.GetConstructors(Declared));
                methods.AddRange(t.GetMethods(Declared));
            }
            catch (Exception) { }
        }
        Parallel.ForEach(Partitioner.Create(methods, EnumerablePartitionerOptions.NoBuffering), new ParallelOptions { TaskScheduler = Workers }, m =>
        {
            if (m.IsAbstract || m.ContainsGenericParameters || (m.Attributes & MethodAttributes.PinvokeImpl) != 0)
                return;
            // A method that cannot be compiled fails at its own first call, as it would without this.
            try { RuntimeHelpers.PrepareMethod(m.MethodHandle); }
            catch (Exception) { }
        });
    }
}
