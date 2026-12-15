librashader 0.12.0, used under the Mozilla Public License 2.0 (it is dual licensed MPL-2.0 or GPL-3.0; the MPL-2.0 option applies).
Source: https://github.com/SnowflakePowered/librashader, tag librashader-v0.12.0.

include/librashader.h: the C API header from that tag, unmodified (MIT, licence text at its top).
SHA-256 5d478897c391af3f60015810b67785ae1a286d262a845485276e36ded9f21e62

The overlay loads librashader.dll at run time and does not link it. The Windows build it ships and was tested with:
librashader-x86_64-windows-v0.12.0-optimized.zip from the release page of that tag,
zip SHA-256 521fe0f364bfa705883f9e99fb1733a3a24f0f403bcc5591b6b78f6cff289183,
librashader.dll SHA-256 1890f647c7fbe52d4cc591526db24367caca284996855c4565c6003c7e46f8cc.
Its source code is available at the address above. LICENSE-MPL-2.0.md is the licence that comes with it.

compat/d3dx9_43.dll is ChaosGate's own stub (overlay/compat), loaded only when the DirectX 9 runtime is missing: the DLL
imports one D3DX9 function for its D3D9 runtime, which ChaosGate never uses.
tools/crt-runtime.ps1 (run by publish.ps1 for the Crt plugin) downloads the zip, checks both hashes and packs the librashader
folder into the Crt plugin's runtime archive. dxcompiler.dll beside librashader.dll is Microsoft's DirectX Shader Compiler,
see DXC/SOURCE.txt.

The shaders ChaosGate ships are in third_party/shaders, each with its own licence and source note.
