# ChaosGate

Unofficial launcher and plugin host for Re-Epitaph (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

Game files are never changed. A saved login is encrypted for your Windows user.

## Install

1. Install the [.NET 8 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/8.0).
2. Unzip the [latest release](https://github.com/dotChaosGate/ChaosGate/releases/latest) anywhere.
3. Start `ChaosGate Launcher.exe`.

Plugins install from the plugin manager in game (Insert).

The overlay works with the game's Vulkan and DX12 renderers; pick one in the official launcher's settings. ChaosGate follows that choice.

The overlay, plugins and auto login are built for Windows. On Linux (Wine or Proton) both renderers work: for Vulkan, ChaosGate puts the Khronos Vulkan loader into the Wine prefix and registers the overlay there. That setup stays after the game closes, so starting the game without ChaosGate also uses that loader. To undo it, run `"ChaosGate Launcher.exe" --wine-undo` in the same prefix. With Vulkan under Proton, HD Text can flicker in chat; DX12 or chat font Type 2 or 3 avoids it. On Mac (CrossOver) use DX12. Linux and Mac are tested by players, not by us.

## Updates

ChaosGate and its plugins update from GitHub. Every release is signed and checked before it installs. Your settings, login and plugins are kept.

## Plugins

See [docs/PLUGINS.md](docs/PLUGINS.md) to write one. To build ChaosGate, see [docs/BUILDING.md](docs/BUILDING.md).

## License

[Mozilla Public License 2.0](LICENSE). Plugins can use any license. Code in `third_party/` keeps its own.

Not affiliated with the Re-Epitaph team or the owners of .hack.
