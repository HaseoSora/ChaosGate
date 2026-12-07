# ChaosGate

Unofficial launcher and in-game plugin host for Re-Fragmented (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

- **Launcher**: updates the game through the official launcher's own code, starts it, and can fill in a saved login. The login is stored with Windows DPAPI for the current user.
- **Overlay**: a Vulkan layer that only games started by ChaosGate load. Game files are never changed.
- **Framework**: loads .NET plugins into the overlay, with a Dear ImGui interface, themes, hot reload and automatic plugin updates. Plugins can draw their own images and change the display settings the game's F1 menu does not offer.

## Building

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

```
git clone --recursive https://github.com/marcovdss/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate.exe` and pick the Re-Fragmented folder if it isn't found automatically.

## Plugins

See [docs/PLUGINS.md](docs/PLUGINS.md) to write your own, starting from [examples/ExamplePlugin](examples/ExamplePlugin).

## License

[Mozilla Public License 2.0](LICENSE). Changes to ChaosGate's own files must stay open source under the same license. Plugins are your own work: they can use any license, open or closed. Bundled code in `third_party/` keeps its own license.

Not affiliated with the Re-Fragmented team or the owners of .hack.
