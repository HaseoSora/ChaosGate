# Building ChaosGate

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

Close the game and ChaosGate, then run:

```
git clone --recursive https://github.com/dotChaosGate/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate Launcher.exe` and pick your game folder if it isn't found automatically.

Builds you make yourself don't update and don't list the official plugins.
