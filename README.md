# ChaosGate

Unofficial launcher and plugin host for .hack//Epitaph (.hack//fragment).

![ChaosGate launcher](docs/launcher.png)

Game files are never changed. A saved login is encrypted for your Windows user.

## Install

1. Install the [.NET 8 Desktop Runtime (x64)](https://dotnet.microsoft.com/download/dotnet/8.0).
2. Unzip the [latest release](https://github.com/dotChaosGate/ChaosGate/releases/latest) anywhere.
3. Start `ChaosGate Launcher.exe`.

Plugins install from the plugin manager in game (Insert).

The overlay works when the game runs on Vulkan or DirectX 12 (DX12), not on OpenGL. With the renderer on Automatic it only loads if the game picks Vulkan. If it doesn't appear, choose Vulkan or DirectX 12 yourself.

Close the game, then choose the renderer under Game settings in ChaosGate or in the official launcher's settings. Both change the same setting.

### Linux and Mac

ChaosGate is made for Windows. Players test it on Linux and Mac; we don't.

- **Linux (Wine or Proton):** Vulkan and DX12 both work.
- **Mac (CrossOver):** use DX12. HD Text and texture packs do not work there yet.

For Vulkan on Linux, ChaosGate installs the Khronos Vulkan loader in the Wine prefix. It stays there after you close the game, and the game uses it even when you start it without ChaosGate. To remove it, run `"ChaosGate Launcher.exe" --wine-undo` in the same prefix.

With Vulkan under Proton, HD Text can flicker in chat. To avoid it, use DX12 or set the font to Type 2 or 3 in the game's F1 menu, under Chat.

## Updates

ChaosGate and the official plugins update from GitHub. Every one of these updates is signed and checked before it installs. Third-party plugins update from their own list and are not signed by ChaosGate. Your settings, login and plugins are kept.

## Features

- Plugin manager in game (Insert). You can minimize it to its title bar. It fades while you drag a slider, so you can see the HUD behind it, and its contents zoom when you resize it.
- Official plugins come from a signed list. You can add third-party plugin lists under Settings, Plugins. Their plugins show a THIRD-PARTY badge and update only from their own list.
- If an official plugin has the same name as a third-party plugin you installed, or a very similar one, yours does not load and shows CONFLICT. You can uninstall it or replace it with the official one.
- The Updates page lists recently updated plugins with the date and what changed.
- When you uninstall a plugin, you can choose to delete its settings too.
- Copy and paste work in ChaosGate's text boxes.
- HD texture packs, including packs with BC1 and BC3 textures. Textures the game has already loaded can often change without a restart; ChaosGate says when one is needed.
- CRT plugin over the whole picture: Basic scanlines, CRT Lottes Fast, CRT Royale, Mega Bezel and your own RetroArch presets. Mega Bezel has sliders and is very demanding: it can crash the game on a weaker PC and takes several seconds to load. Plugin windows stay sharp unless you turn on "Filter plugin windows too". ChaosGate's own windows stay sharp, except while a plugin has a pop-up open.
- ItemIcons shows armour slot and weight (light, medium, heavy) on armour icons.
- For plugin makers: plugin API up to level 25. See [docs/PLUGINS.md](docs/PLUGINS.md).

## Changelog

### 0.8.40

- With Inkwell on, the light in Lia Fail no longer changes when you turn the camera.
- With Inkwell on, the light on characters fades instead of jumping near groups of lamps.
- With Inkwell on, a town or field no longer takes the look of a dungeon for a moment while the camera stands still.

### 0.8.39

- Plugins can add cel shading, drawn shadows and outlines to the game (API level 25). The new Inkwell plugin uses it.
- Fragment Ultrawide handles more resolutions and HUD scales on Vulkan. By HaseoSora.
- The Find button also finds the game through shortcuts named Epitaph.
- Fixed the overlay not loading after you changed the renderer in the official launcher while ChaosGate was open.
- A damaged game settings file no longer turns off the Play button.
- On Linux, Play can't be pressed a second time while the game is starting.
- On Mac and in the Steam Deck's Gaming Mode, menu windows stay inside the game window.
- Clearer wording in the launcher and the plugin manager.

### 0.8.38

- Menu windows can leave the game window on DX12 too.
- The Updates page lists recently updated plugins.
- What's new stays on the launcher's Updates tab, with the notes of earlier versions.
- Shorter freezes when plugins load or update.
- Fixed the overlay missing on some DX12 starts, or turning off when the game re-creates its window.
- A damaged settings file is replaced by its last good copy.
- Starts on more Wine and Proton builds.

### 0.8.37.1

- Hovering a plugin's Update button shows only what changed since your version.

### 0.8.37

- Plugins can move, scale and hide other plugins' windows (API level 23, by XeroOmega). Moving the game's own HUD and Smooth Fields (API level 24) come in a later update.
- Texture packs show each row at its own art's scale.
- Fixed a game crash when a dead key (´ ` ~ ^) is typed while a ChaosGate window has the keyboard.
- Custom background and accent colours, from a colour grid.
- The Classic menu theme is now called Slate.
- Plugin settings have their own tab, and the launcher settings are grouped.
- Long launcher messages and plugin errors show in full when you hover over them.

### 0.8.36

- Plugins can ask for ultrawide from the next game start (API level 22). Fragment Ultrawide by HaseoSora uses it, on Vulkan and DX12.
- Ultrawide says when a resize or the Aspect ratio setting needs a restart, and when turning it off needs one.
- The plugin browser can sort by Recently updated.
- Texture plugins that need a restart now say so.

### 0.8.34

- Works with client 0.1.825a.
- Plugin settings windows open at the height of their content.
- Plugins whose changes need a game restart say so on their card, in their settings and in a toast (API level 21).
- Plugins reload when files in their subfolders change, such as their art.
- The repository box shows an example address, and docs/PLUGINS.md explains how to host a plugin list on GitHub.

### 0.8.33

- New CRT plugin: Basic scanlines, CRT Lottes Fast, CRT Royale, Mega Bezel and custom .slangp presets, on Vulkan and DX12.
- Mega Bezel comes in four versions (Potato, STD, STD without reflection, ADV) with settings you can adjust and paste, and a warning that it is heavy.
- Fixed the black block and corner garbage with 3D 1 curvature on Vulkan.
- New option "Filter plugin windows too" in the CRT plugin. ChaosGate's own windows, the plugin manager and toasts stay sharp above the filter.
- Copy and paste work in ChaosGate text boxes.
- Third-party plugin repositories, under Settings, Plugins.
- A third-party plugin whose name the official list takes is held, and can be replaced with the official one.
- Names that only look like an official plugin's name are refused.
- Uninstalling a plugin can delete its settings.
- Texture packs: BC1 and BC3 art.
- Textures that were already loaded when their swap was registered are found without a restart, on Vulkan and DX12.
- The plugin manager minimizes, fades while a slider is held and scales with the window.
- Plugin cards no longer catch the mouse wheel.
- Plugin API levels 17 to 20. Code caves for plugins (level 18); ItemIcons uses them for armour weight icons.
- Plugins can carry their pictures in an art folder.
- Third-party notices cover the CRT shaders, librashader and DXC.

## Plugins

See [docs/PLUGINS.md](docs/PLUGINS.md) to write one. To build ChaosGate, see [docs/BUILDING.md](docs/BUILDING.md).

## Third-party code

THIRD-PARTY-NOTICES.txt in the release lists the code and data inside the program: Dear ImGui, the stb headers, ProggyClean and ProggyForever, bcdec, CRT Lottes Fast, Vulkan-Headers, librashader.h, the MinGW-w64 runtime, the Vulkan loader and Unicode confusables.txt. The sources and licences of everything else are in `third_party/`.

The CRT plugin carries its shaders and libraries in its own package, each with its licence and source note:

- Mega Bezel 1.17.1 by HyperspaceMadness, GPL 3. Some of its shaders are GPL 2 or later, as their headers say.
- crt-royale by TroggleMonkey, GPL 2 or later, and the other shaders from libretro/slang-shaders at commit 5abc837. CRT Lottes Fast is public domain.
- librashader 0.12.0 by chyyran, MPL 2.0. It is loaded at run time, not linked.
- DirectX Shader Compiler 1.10.2611 by Microsoft, unmodified, NCSA and MIT licences.

ChaosGate changed two shader files, each marked in its header: `royale-geometry-functions.inc` in Mega Bezel and `geometry-functions.h` in crt-royale. Both got a guard against NaN in the sphere mapping, which broke 3D 1 curvature on Vulkan. Every other shader file is unmodified.

bcdec (MIT or Unlicense) decodes BC1 to BC7 in the overlay. rgbcx (MIT or public domain) is used only by `tools/texpack-bc`, which converts texture packs; it is not part of the release.

## License

[Mozilla Public License 2.0](LICENSE). Plugins can use any license. Code in `third_party/` keeps its own.

Not affiliated with the .hack//Epitaph team or the owners of .hack.
