# Changelog

## Next

- Plugins can move, resize and hide parts of the game's own HUD, by XeroOmega. HUD Layout Editor works without the Core Pack.
- Smooth Fields, also by XeroOmega, works without the Core Pack too. It calms the flicker in the blurred distance. Vulkan only.
- For plugin makers: `TextureSwap.Update` and `HudLayout.SetClipOverrides` (API level 29).

## 0.8.47

- Old profiles get your current plugin settings the next time the game starts.
- Profiles also keep the ChaosGate theme and your custom colours.
- Root Town - Weather and Time works again while Inkwell is on.
- If a missing or damaged DLL keeps the game from starting, the launcher names it.
- The launcher log shows your Windows, Wine or Proton version.
- View log works on Wine and Proton.
- On a Wine version that is too old for the game, the launcher says so before it starts.
- Updates work when ChaosGate isn't in a folder of its own, for example right in D:\. Unzip this version over the old one once.
- Inkwell: the rings of the Chaos Gate in Dun Loireag are no longer cut off by the clouds.
- Inkwell: Soft glow no longer covers lava fields in orange.

## 0.8.46

- Works with the Epitaph update v0.1.825a_1 and official launcher 0.1.23.
- The game opens on the screen you pick in Game settings.
- After a game update, a notice names the plugins that need an update.
- After a crash, the launcher offers to start the game once without the overlay and plugins.
- Profiles also keep your plugin settings. Overwrite an old profile once to add them.
- The game no longer crashes at the start on DX12 while Steam's overlay is on.
- Inkwell: flames and spells can throw shadows. Off by default. Needs Inkwell 0.9.5.
- Inkwell: shadows fade in fog, and the sky no longer glows over things in front of it.
- For plugin makers: `NeedsUpdate` (API level 28).

## 0.8.45.3

- The start hint shows the right name of your menu key. Home was shown as Num 7.
- Clearer messages in the launcher and the plugin manager.
- Profiles show the plugin names you see in the list.

## 0.8.45.2

- Inkwell: spell effects, status icons, rain and mist no longer cut gaps into the outlines.

## 0.8.45.1

- ChaosGate updates itself again on Linux.

## 0.8.45

- Ready for plugin updates that come straight from their makers. We still check every new plugin before it's listed.
- The saved login is filled in at once, so a key press or click can't mess it up.
- With the renderer on Automatic, ChaosGate also loads when your PC can't run Vulkan.
- Play and the server light keep working when a download or stream fills your connection.
- Plugin installs wait while your antivirus checks the new files.
- Texture packs also change the start screen on DX12.
- Fragment Ultrawide on Vulkan keeps the chat background in place at every chat size. By HaseoSora.
- Inkwell: cleaner shadows, spells light up the room, and lights have a soft glow. Needs Inkwell 0.9.3.
- Inkwell: water isn't dark anymore, and outlines also work with FXAA.
- Inkwell: characters no longer turn blue when the game starts fast on DX12.
- Inkwell runs faster.

## 0.8.44

- Plugins no longer run out of memory watch slots. Custom HUD, Area Map and other plugins work together.
- Fixed a rare crash when a plugin starts or stops watching the game.

## 0.8.43

- Texture pack updates show on the Updates page. Needs Texture Packs 1.4.4.
- CRT filters cover the whole window with Fragment Ultrawide on.
- Fragment Ultrawide on DX12 keeps the HUD at the screen edges at every UI resolution.
- The saved login is only typed into the login box.
- From this version on, an update that gets cut off no longer breaks ChaosGate.
- The launcher says why the game closed when it closes right after starting.
- Clearer launcher messages for a missing ISO, no connection and failed updates.
- The launcher log leaves out your computer's user name.
- For plugin makers: `OfferUpdate`, and several keys in one `RequestTextureSwap` (API levels 26 and 27).

## 0.8.42

- Inkwell and Fragment Ultrawide work together on Vulkan. By HaseoSora.

## 0.8.41

- In windows outside the game you can type in search boxes, and quick clicks work.
- The launcher shows how many plugins are on. Hover over the row for their names.

## 0.8.40

- Inkwell: Lia Fail's light no longer changes with the camera.
- Inkwell: characters don't flicker near lamps.
- Inkwell: towns don't look like a dungeon for a moment.

## 0.8.39

- Plugins can add cel shading, drawn shadows and outlines to the game (API level 25). The new Inkwell plugin uses it.
- Fragment Ultrawide handles more resolutions and HUD scales on Vulkan. By HaseoSora.
- The Find button also finds the game through shortcuts named Epitaph.
- Fixed the overlay not loading after you changed the renderer in the official launcher while ChaosGate was open.
- A damaged game settings file no longer turns off the Play button.
- On Linux, Play can't be pressed a second time while the game is starting.
- On Mac and in the Steam Deck's Gaming Mode, menu windows stay inside the game window.
- Clearer wording in the launcher and the plugin manager.

## 0.8.38

- Menu windows can leave the game window on DX12 too.
- The Updates page lists recently updated plugins.
- What's new stays on the launcher's Updates tab, with the notes of earlier versions.
- Shorter freezes when plugins load or update.
- Fixed the overlay missing on some DX12 starts, or turning off when the game re-creates its window.
- A damaged settings file is replaced by its last good copy.
- Starts on more Wine and Proton builds.

## 0.8.37.1

- Hovering a plugin's Update button shows only what changed since your version.

## 0.8.37

- Plugins can move, scale and hide other plugins' windows (API level 23, by XeroOmega). Moving the game's own HUD and Smooth Fields (API level 24) come in a later update.
- Texture packs show each row at its own art's scale.
- Fixed a game crash when a dead key (´ ` ~ ^) is typed while a ChaosGate window has the keyboard.
- Custom background and accent colours, from a colour grid.
- The Classic menu theme is now called Slate.
- Plugin settings have their own tab, and the launcher settings are grouped.
- Long launcher messages and plugin errors show in full when you hover over them.

## 0.8.36

- Plugins can ask for ultrawide from the next game start (API level 22). Fragment Ultrawide by HaseoSora uses it, on Vulkan and DX12.
- Ultrawide says when a resize or the Aspect ratio setting needs a restart, and when turning it off needs one.
- The plugin browser can sort by Recently updated.
- Texture plugins that need a restart now say so.

## 0.8.34

- Works with client 0.1.825a.
- Plugin settings windows open at the height of their content.
- Plugins whose changes need a game restart say so on their card, in their settings and in a toast (API level 21).
- Plugins reload when files in their subfolders change, such as their art.
- The repository box shows an example address, and docs/PLUGINS.md explains how to host a plugin list on GitHub.

## 0.8.33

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
