# ChaosGate

Unofficial launcher and plugins for .hack//Epitaph (.hack//fragment). It doesn't change any game files.

![ChaosGate launcher](docs/launcher.png)

## Install

1. Install the [.NET 8 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/8.0).
2. Unzip the [latest release](https://github.com/dotChaosGate/ChaosGate/releases/latest) into a new folder, for example `C:\ChaosGate`. Don't use the game's folder.
3. Start `ChaosGate Launcher.exe` and press Play.

In game, press Insert to open the plugin manager. If nothing opens, close the game and set the renderer to Automatic, Vulkan or DirectX 12 under Game settings. OpenGL doesn't work.

ChaosGate and its plugins update from GitHub, and the updates are signed. You keep your settings and login. A saved login is encrypted for your Windows user.

## Plugins

- **Area Map**: a minimap in the corner, or a see-through map over the screen.
- **Background Controller**: your controller keeps working when the game is in the background.
- **Chaos KBM**: keyboard and mouse controls with a hotbar. Early experimental version.
- **CRT**: scanlines and CRT filters, including Mega Bezel and your own RetroArch presets.
- **Custom HUD**: new party plates, target plate, menus and notifications.
- **Fragment Ultrawide**: fits the game to ultrawide screens. By HaseoSora.
- **HD Text**: sharper text and numbers.
- **Inkwell**: anime look with cel shading and drawn shadows.
- **Interface Link**: one colour for all the interface plugins.
- **Item Icons**: new icons for weapons, armour and items.
- **Menu Colours**: recolours the game's menu windows.
- **No Camera Shake**: stops the camera from shaking. By edelarrow.
- **Ping**: shows your ping to the server.
- **Texture Packs**: loads HD texture packs.

The [full list](https://github.com/dotChaosGate/plugins#readme) has more, made by other players.

You can add other people's plugin lists under Settings, Plugins, Third-party repositories. Those aren't signed by ChaosGate.

Want to make one? See [docs/PLUGINS.md](docs/PLUGINS.md).

## Linux and Mac

ChaosGate is made for Windows. Players use it on Linux and Mac too, but we don't test it there.

- **Linux**: needs Proton 9 or Wine 9, or newer. Vulkan and DX12 both work. If HD Text flickers in chat on Vulkan, use DX12 or set the chat font to Type 2 or 3 in the F1 menu.
- **Mac (CrossOver)**: use DX12. HD Text and texture packs don't work there yet.

On a Steam Deck or with Steam on Linux:

1. In Steam, choose Add a Non-Steam Game and pick `ChaosGate Launcher.exe`.
2. Under Properties, Compatibility, pick Proton Experimental.
3. Start it once. If it asks for .NET, close it, open Protontricks, pick ChaosGate and install `dotnetdesktop8`.
4. Always start ChaosGate from Steam.

For Vulkan on Linux, ChaosGate adds the Khronos Vulkan loader to your Wine prefix. It stays there, and the game uses it without ChaosGate too. To remove it, run `"ChaosGate Launcher.exe" --wine-undo` in the same prefix.

## More

- [Changelog](CHANGELOG.md)
- [Building ChaosGate](docs/BUILDING.md)

## Credits

The CRT plugin uses Mega Bezel by HyperspaceMadness (GPL 3, some shaders GPL 2 or later), crt-royale by TroggleMonkey (GPL 2 or later), other shaders from libretro/slang-shaders, librashader by chyyran (MPL 2.0) and Microsoft's DirectX Shader Compiler. We changed one geometry file in Mega Bezel and one in crt-royale. Both are marked in their headers.

Everything else is listed with its license in `THIRD-PARTY-NOTICES.txt` and `third_party/`.

## License

[Mozilla Public License 2.0](LICENSE). Plugins can use any license.

Not affiliated with the .hack//Epitaph team or the owners of .hack.
