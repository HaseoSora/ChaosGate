# Building ChaosGate

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

```
git clone --recursive https://github.com/dotChaosGate/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate Launcher.exe` and pick your game folder if it isn't found automatically.

Builds you make yourself never update themselves.

## Texture pack test

Build the test layer with `CHAOSGATE_TEST=1` and run `tools/test-streamed-texture-pack.ps1 -LlvmMingw C:\path\to\llvm-mingw`. Pass `-Renderer DX12` for the DX12 variant. The tests use synthetic texture data to check that malformed and duplicate entries are rejected, a matching upload gets a 4× replacement, and unregistering the pack restores the original pixels. The test uses a temporary data directory and runs without the game.
