# Writing a ChaosGate plugin

A plugin is a .NET 8 class library that ChaosGate loads into the game. It draws with Dear ImGui and can read window messages, show notifications and save settings. `examples/ExamplePlugin` is a complete plugin to copy from.

## Rules

Plugins run on a shared server. They must follow the Re-Fragmented server rules:

- No automation: nothing that plays for the player.
- No hidden game information: no RNG, drop tables, enemy stats or anything else the game does not show.
- Nothing that replaces a game mechanic or an item players earn or buy, such as a map reveal.
- Never read, store or send the player's login or the server address.

ChaosGate never changes game files, and plugins should not either.

## Quick start

1. Clone the repo with `--recursive` and install the .NET 8 SDK.
2. Copy `examples/ExamplePlugin` to a new folder next to it, for example `examples/MyPlugin`.
3. Rename the `.csproj`, the namespace, and `InternalName`, `Name` and `Assembly` in `plugin.json`.
4. Build and copy it into ChaosGate in one step:

   ```
   dotnet build -c Release -p:ChaosGateData=<ChaosGate>\data
   ```

   `<ChaosGate>\data` is the `data` folder next to `ChaosGate.exe`, or `%LOCALAPPDATA%\ChaosGate` when that folder is not writable.
5. Start the game through ChaosGate, press Insert, and enable the plugin on the Installed page.

After that, every build reloads the plugin in the running game, unless hot reload is off in the plugin manager's Settings.

A plugin outside this repo can reference `framework\ChaosGate.Framework.dll` from a ChaosGate install instead of the project. Keep `Private="false"` so the framework is not copied next to the plugin.

## plugin.json

| Field | Meaning |
|---|---|
| `InternalName` | Unique id. Also the folder name and the settings folder name. |
| `Name` | Name shown in the plugin manager. |
| `Author`, `Description`, `Tags` | Shown in the plugin manager. |
| `Version` | `major.minor.patch`. A higher version in `plugins-available` updates installed copies. |
| `Assembly` | The plugin's DLL file name. |
| `ApiLevel` | `1` for the standard API (ChaosGate 0.4.0 or later), `3` when the plugin uses `context.Memory` (0.6.0 or later), `5` when it uses `Game.SetDisplay`, `7` when it uses `GameTexture` (both 0.8.0 or later), `9` when it uses `Draw.Polygon` or `Draw.Polyline` (0.8.4 or later). A ChaosGate that does not offer the level keeps the installed version and says the plugin needs a newer ChaosGate. |
| `Changelog` | Shown in the plugin manager. `\n` starts a new line. |

## Lifecycle and threads

The plugin class implements `IChaosPlugin`:

| Member | Called | Thread |
|---|---|---|
| `Initialize(PluginContext)` | once after loading | render |
| `Draw()` | every frame, inside the ImGui frame | render |
| `HasSettings`, `DrawSettings()` | while its settings window is open | render |
| `Dispose()` | on disable, uninstall, update and hot reload | render |
| `context.Update` event | every frame, before `Draw` | render |
| `context.WindowMessage` event | every window message, before the game sees it | window |

- Unsubscribe from every event in `Dispose`. A plugin is unloaded and loaded again on every hot reload.
- `Dispose` is not called when the game closes. Save settings soon after they change.
- Do little in `WindowMessage`. Set a flag there and act on it in `Update`.
- Long work such as file or network access belongs on a background task. Stop that task in `Dispose`.
- An exception in `Draw`, `DrawSettings` or `Update` stops the plugin and is written to the log. Three exceptions from `WindowMessage` in one session stop the whole plugin too. A stopped plugin stays switched on, and its card offers Retry and Turn off.
- If a `WindowMessage` handler is still running when the plugin is unloaded, `Dispose` runs on a later frame. No handler starts after the unload.
- Catch exceptions on your own threads and tasks. They are logged, but an uncaught exception on a thread closes the game.
- ImGui calls left open (a `Begin` without `End`, a `Push` without `Pop`) are closed after each call and logged once.

## API

`PluginContext`:

- `Manifest`: the plugin's `plugin.json`.
- `Log.Info(...)`, `Log.Error(...)`: written to `data\logs\overlay-<pid>.log`.
- `LoadConfig<T>()`, `SaveConfig<T>(config)`: `data\pluginConfigs\<InternalName>\config.json`. Only public properties are saved. `Vector2` and `Vector4` have none, so store numbers or `float[]`. Saving writes a file, so wait until a value stops changing instead of saving every frame.
- `ConfigDirectory`: the plugin's own folder for other files.
- `Update` event: every frame on the render thread, before `Draw`.
- `WindowMessage` event: every window message on the window thread, before the game sees it. Set `Handled = true` (and `Result`) to keep it from the game.
- `Notify(title, text, kind)`: a corner notification. Safe from any thread.
- `Game.WindowHandle`, `Game.IsFocused`, `Game.Time` (seconds), `Game.ClientVersion`.
- `Game.TextInputOpen`: chat or the login box has the keyboard. Ignore hotkeys while it is true.
- `Game.OverlayMenuOpen`: the plugin manager is open.
- `Memory` (API level 3): memory access with signature scanning. Signatures can break on any client update.
- `Game.SetDisplay(command)` (API level 5): changes a display setting live through the game's own console handler. Only these are accepted: `hdr on|off`, `exposure 0.5-2`, `ssao 0-1`, `shadow_distance 0-24000`, `distant_lod on|off`, `presentation_filter linear|nearest`, `deflicker on|off`. `Game.DisplayState` shows whether it is ready.
- `GameTexture` (API level 7): `GameTexture.Create(width, height, rgba)` uploads 8-bit RGBA pixels (sRGB, straight alpha, up to 2048x2048) and `Draw.Image(texture, min, max, uv0, uv1, tint)` draws them. Create, `Update` and `Dispose` work from any thread; the image shows from the next frame. Textures a plugin does not dispose are freed when it unloads.

`IChaosPlugin.HasSettings`: return `true` to get a Settings button on the plugin's card. The button opens a window whose body is `DrawSettings()`.

`Ui` wraps Dear ImGui: windows, text, buttons, checkboxes, sliders, combos, colour pickers, tables, tabs, popups and tooltips. Buttons and checkboxes get the ChaosGate look. `Draw` draws `Line`, `Rect`, `RectFilled`, `Gradient`, `Triangle`, `Hexagon`, `Text`, `TextSpaced` (letter-spaced captions) and `Image` (a `GameTexture`). Pass `foreground: true` to draw over every window.

- `Draw.Polygon(points, color)` (API level 9) fills a convex shape in one piece, in either winding. Use it for translucent shapes: two `Triangle` calls that share an edge show a faint line along it, because each edge is anti-aliased.
- `Draw.Polyline(points, color, thickness, closed)` (API level 9) draws a connected line through the points. `closed: true` joins the last point to the first.
- Both take a `ReadOnlySpan<Vector2>` of up to `Draw.MaxPolyPoints` (1024) points and allocate nothing; a `stackalloc` span works. Longer spans draw nothing. `Colors` gives the current ChaosGate theme colours, so a plugin matches the user's theme.

## Sharing a plugin

Put the plugin folder (DLL plus `plugin.json`) in `plugins-available` of a ChaosGate install, and install it from the All plugins page. A plugin in its own files can use any license. See [LICENSE](../LICENSE).
