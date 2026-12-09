# ChaosGate

Unofficial launcher and in-game plugin host for Re-Fragmented (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

- **Launcher**: updates the game through the official launcher's own code, starts it, and can fill in a saved login. The login is stored with Windows DPAPI for the current user.
- **Overlay**: a Vulkan layer that only games started by ChaosGate load. Game files are never changed.
- **Framework**: loads .NET plugins into the overlay, with a Dear ImGui interface, themes, hot reload and automatic plugin updates. Plugins can draw their own images and change the display settings the game's F1 menu does not offer.

## Updates

The game itself is updated by the official launcher's code, as before. ChaosGate and the official plugins update from GitHub releases. Each release is signed, and ChaosGate checks the signature and the file hashes before it installs anything.

- ChaosGate checks for a new version when it starts (never while the game runs). Open About to update, or turn on "Install automatically" in Settings. "Go back" restores the previous version.
- Your settings, login and plugins are kept. If a new version does not start, ChaosGate puts the old one back.
- Official plugins show OFFICIAL on their card. Plugins you add yourself show UNVERIFIED.
- After a game update, official plugins made for the old game version wait for their update instead of loading. A broken plugin version can be revoked, and the overlay can be switched off for one game version. Both work offline from the last list ChaosGate saw.
- New plugins and plugin updates can come out as testing versions first. Turn on "Receive testing versions" in Settings, then choose which plugins get them in their details. Testing copies show TESTING on their card.
- Test versions of ChaosGate itself come only with "ChaosGate test versions" turned on.
- Builds you make yourself never update themselves.

## Building

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

```
git clone --recursive https://github.com/dotChaosGate/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate.exe` and pick the Re-Fragmented folder if it isn't found automatically.

## Plugins

See [docs/PLUGINS.md](docs/PLUGINS.md) to write your own, starting from [examples/ExamplePlugin](examples/ExamplePlugin).

## License

[Mozilla Public License 2.0](LICENSE). Changes to ChaosGate's own files must stay open source under the same license. Plugins are your own work: they can use any license, open or closed. Bundled code in `third_party/` keeps its own license.

Not affiliated with the Re-Fragmented team or the owners of .hack.
