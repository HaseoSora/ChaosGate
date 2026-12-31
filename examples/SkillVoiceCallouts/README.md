# Skill Voice Callouts 1.0.10

Optional English and Japanese voice callouts when a player's named weapon
skill or spell executes. The local character's class determines which voices
can be selected, without restricting gender. The settings include volume,
voice selection, and a playable preview.

## Character voice preferences

Log in to a character and open **Skill Voice Callouts** settings. Every
class offers **No Voice** in the Voice selector. It mutes that character's
own skill and spell callouts in both languages, without turning off the
plugin or other-player callouts. Select a named voice again to unmute.
Named voice choices are saved separately for English and Japanese on each
character. Character switches and restarts restore the appropriate choice
automatically, including between two characters of the same class. Existing
class defaults are preserved for characters that have not made a selection.

Keep the existing `data/pluginConfigs/SkillVoiceCallouts/config.json` and
lossless voice pack when updating. New profile keys are derived locally
from the verified HUD character identity and class; raw IDs are not logged
or saved. Character preferences are device-local and are not shared with
other players.

## Experimental party voices

Enable other-player skill callouts and select **Use saved class voices for party members only**.
Join a party and wait a few seconds. Each recognized teammate gets a random
voice from their class, regardless of gender. Choose another voice or No Voice
beside their name. Party choices are saved per character, class and language.
The other-player volume is independent of your own. Disable party mode to
return to the older model-based selection.

Field casts use a matching character ID when available. Otherwise the plugin
tries a unique class and model match when roster and avatar counts agree.
This fallback can misidentify a caster. Ambiguous casts may be silent.
Class detection and identity persistence were observed in game. Party playback
still needs wider testing. Report the game version, class, skill and what
you heard. Keep your local configuration and fingerprint key private.

## Installation

The plugin requires the compatible **Quarantine-Skill-Voices-Lossless.zip**
archive in `data/pluginConfigs/SkillVoiceCallouts/`. If missing or invalid,
open the plugin settings and select **Download voice pack**. The optional
download is initiated only by the user, uses a fixed HTTPS release URL, and
checks the exact byte length, SHA-256, and expected FLAC archive layout
before installing. The archive remains zipped. Cancel or retry a download
without replacing an existing pack if verification fails.

Manual installation is supported from the same release:
https://github.com/HaseoSora/Skill-Voice-Callouts/releases/download/voice-pack-v1/Quarantine-Skill-Voices-Lossless.zip

- Size: 343398386 bytes
- SHA-256: `E8ED0E49B121A15CED384CB8AD5D19C3F22E8F5BC4DD837449583074AAF02CD1`

The audio is hosted separately from the plugin source and catalog. No ISO
loader is included.

Also supports Epitaph 0.1.825a_1 (32BFBABE4E84B421B1BF53BC26479060AE5724C32219B293B8EE512C398702FD). The earlier compatible client has SHA-256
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

Local callouts ignore the act=0 cleanup phase at the end of extended spells; distinct casts remain independent without a cooldown. Live v1.0.2 Wavemaster testing confirmed 10 genuine spell executions and 10 callouts, with no duplicate cleanup callouts. Remote-player detection is unchanged.

The tests include independent character profiles, all six No Voice choices,
English/Japanese preferences, JSON reload and legacy settings migration,
native layout decoders, local and remote skill execution
deduplication, scene transitions, model routing, invalid/foreign actor and
weapon-skill rejection, 41 standard character types in both languages, and
full decoding of the 6,501 recordings with a supplied archive. Download tests cover checksum, length, layout, cancellation and preserving an existing archive on failure.

## Scope and safety

Playback only: no automation, input simulation, gameplay memory writes,
game server connections, or login/server-address reads, logging or storage. The only network request is the optional user-initiated voice pack download.
The verified client's session pointer is obtained through one ChaosGate root watch, held across login and character selection until a valid playable session is found, then released immediately. Permanent watch
failures stop automatic detection. Native read access is guarded by a client
hash, signature, stable scene snapshots and bounded record/table reads.
Only known named skill execution and the corresponding caster's class/model
are used to route audio. Remote diagnostics (including periodic probe summaries) are off by default and do not log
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
