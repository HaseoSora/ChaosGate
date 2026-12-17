using ChaosGate;

namespace FragmentUltrawide;

public sealed class Plugin : IChaosPlugin
{
    public void Initialize(PluginContext context)
    {
        context.Log.Info("21:9 and edge HUD for Vulkan and DX12 are selected at game startup. Restart the game after changing this plugin's On/Off switch.");
    }

    public void Dispose() { }
}
