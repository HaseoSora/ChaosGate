# ChaosGate

Unofficial launcher and in-game plugin host for Re-Fragmented (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

- **Launcher**: updates the game through the official launcher's own code, starts it, and can fill in a saved login. The login is stored with Windows DPAPI for the current user.
- **Overlay**: a Vulkan layer that only games started by ChaosGate load. Game files are never changed.
- **Framework**: loads .NET plugins into the overlay, with a Dear ImGui interface, themes and hot reload.

## Building

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

```
git clone --recursive https://github.com/marcovdss/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate.exe` and pick the Re-Fragmented folder if it isn't found automatically.

Not affiliated with the Re-Fragmented team or the owners of .hack.
