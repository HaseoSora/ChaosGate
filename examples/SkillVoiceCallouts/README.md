# Skill Voice Callouts 1.0.0

Optional English and Japanese voice callouts when a player's named weapon
skill or spell executes. The local character's class determines which voices
can be selected, without restricting gender. The settings include volume,
voice selection, and a playable preview.

Other-player voices are opt-in, with their own volume. Standard character
model types map to class/gender defaults. This is an entirely local audio
effect, not voice preference synchronization, and the remote behavior is
experimental.

## Installation

The plugin requires an existing compatible **Quarantine-Skill-Voices-Lossless.zip**
archive in `data/pluginConfigs/SkillVoiceCallouts/`. The voice archive must
remain zipped. Audio is not included in this public source repository or
submission; use only a compatible voice archive you are authorized to use.
Without it, the plugin settings report that the pack is missing and allow retry.
No ISO loader, network downloader, or asset distribution is included.

The current compatible client executable has SHA-256
`E70766ED4BB0A969A14AC7FF4F3508C6E336C91A54A72740D977DA1E65D63655`.
Other clients are rejected before reading game memory.

## Build

From this directory, with the .NET 8 SDK and the ChaosGate source checkout:

    dotnet build -c Release SkillVoiceCallouts.csproj

Alternatively reference an installed framework rather than the checkout:

    dotnet build -c Release SkillVoiceCallouts.csproj -p:ChaosGateFramework="<ChaosGate>/framework/ChaosGate.Framework.dll"

Passing `-p:ChaosGateData="<ChaosGate>/data"` copies the DLL and manifest into
the installed plugins directory. The framework itself is not copied.

## Tests

    dotnet run -c Release --project tests/VoiceTests.csproj -- --layout-only

To also check the full compatible FLAC archive locally:

    dotnet run -c Release --project tests/VoiceTests.csproj -- --pack-only "<voice archive path>"

The tests include native layout decoders, local and remote skill execution
deduplication, scene transitions, model routing, invalid/foreign actor and
weapon-skill rejection, 41 standard character types in both languages, and
full decoding of the 6,501 recordings with a supplied archive.

## Scope and safety

Playback only: no automation, input simulation, gameplay memory writes,
network connections, or login/server-address reads, logging or storage.
The verified client's session pointer is obtained through one short-lived
ChaosGate root watch and the watch is released immediately. Permanent watch
failures stop automatic detection. Native read access is guarded by a client
hash, signature, stable scene snapshots and bounded record/table reads.
Only known named skill execution and the corresponding caster's class/model
are used to route audio. Remote diagnostics are off by default and do not log
raw player IDs, account names or positions. Existing player choices are saved
through the standard plugin ConfigDirectory.

Tested in game on ChaosGate 0.8.44 with local weapon skills and spells and
remote Twinblade, Long Arm, Wavemaster and Blademaster skill/spell events.
Heavy Blade/Heavy Axe remote audio and the corrected female Wavemaster
mapping have been verified in automated tests, not live multiplayer.
The plugin does not synchronize other players' chosen voices.

## Standard remote voices

| Class | Male types / voice | Female types / voice |
|---|---|---|
| Twinblade | A-D / Kite | E-H / Natsume |
| Blademaster | A-F / Orca | G-J / Mia |
| Heavy Blade | A, B, E / Sanjuro | C, D, F / BlackRose |
| Heavy Axe | A-B / Piros | C-E / Terajima Ryoko |
| Long Arm | A-C / Nuke Usagimaru | D-F / Gardenia |
| Wavemaster | A-C / Wiseman | D-F / Mistral |

Special/nonstandard Wavemaster index 6 is unverified. It remains silent
unless the user explicitly enables class-only fallback.
