using ChaosGate;

namespace FragmentUltrawide;

public sealed class Plugin : IChaosPlugin
{
    public void Initialize(PluginContext context)
    {
        // The overlay reads the setting only at game start.
        if (!context.RequestUltrawide(true))
            context.Log.Info("Ultrawide could not be turned on: overlay.ini could not be written.");
    }

    public void Dispose() { }
}
