# Building ChaosGate

Requirements: .NET 8 SDK, Git for Windows, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw).

```
git clone --recursive https://github.com/dotChaosGate/ChaosGate
cd ChaosGate
./publish.ps1 -LlvmMingw C:\path\to\llvm-mingw
```

The build goes to `dist`. Start `ChaosGate Launcher.exe` and pick your game folder if it isn't found automatically.

Builds you make yourself never update themselves.
