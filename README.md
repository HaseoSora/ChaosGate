# ChaosGate

Unofficial launcher and in-game plugin host for Re-Fragmented (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

- **Launcher**: updates the game through the official launcher's own code, starts it, and can fill in a saved login. The login is stored with Windows DPAPI for the current user.
- **Overlay**: a Vulkan layer that only games started by ChaosGate load. Game files are never changed.
- **Framework**: loads .NET plugins into the overlay, with a Dear ImGui interface, themes, hot reload and automatic plugin updates. Plugins can draw their own images and change the display settings the game's F1 menu does not offer.

## Install

1. Install the [.NET 8 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/8.0) if you don't have it.
2. Download `ChaosGate-<version>.zip` from the [latest release](https://github.com/dotChaosGate/ChaosGate/releases/latest) and unzip it to a folder of your choice.
3. Start `ChaosGate.exe`. Pick your Re-Fragmented folder if it isn't found automatically.

Plugins don't come with ChaosGate. Install the ones you want from the plugin manager in game (Insert opens it). They download from [dotChaosGate/plugins](https://github.com/dotChaosGate/plugins).

## Updates

The game itself is updated by the official launcher's code, as before. ChaosGate and the official plugins update from GitHub releases. Each release is signed, and ChaosGate checks the signature and the file hashes before it installs anything.

- ChaosGate checks for a new version when it starts (never while the game runs). Open About to update, or turn on "Install automatically" in Settings. "Go back" restores the previous version.
- Your settings, login and plugins are kept. If a new version does not start, ChaosGate puts the old one back.
- Official plugins show OFFICIAL on their card. Plugins you add yourself show UNVERIFIED.
- After a game update, official plugins made for the old game version wait for their update instead of loading. A broken plugin version can be revoked, and the overlay can be switched off for one game version. Both work offline from the last list ChaosGate saw.
- New plugins and plugin updates can come out as testing versions first. Turn on "Receive testing versions" in Settings, then choose which plugins get them in their details. Testing copies show TESTING on their card.
- Test versions of ChaosGate itself come only with "ChaosGate test versions" turned on.

## Plugins and building

See [docs/PLUGINS.md](docs/PLUGINS.md) to write your own plugin, starting from [examples/ExamplePlugin](examples/ExamplePlugin). To build ChaosGate from source, see [docs/BUILDING.md](docs/BUILDING.md).

## License

[Mozilla Public License 2.0](LICENSE). Changes to ChaosGate's own files must stay open source under the same license. Plugins are your own work: they can use any license, open or closed. Bundled code in `third_party/` keeps its own license.

Not affiliated with the Re-Fragmented team or the owners of .hack.
