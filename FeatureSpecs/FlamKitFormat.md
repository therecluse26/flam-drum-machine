# FlamKit Kit Format (`flamkit.yaml`)

**Format version:** 1 (`FLAMKIT_FORMAT_VERSION` in `Source/Formats/FlamKitLoader.h`)

This document describes exactly what `FlamKitLoader` (`Source/Formats/FlamKitLoader.cpp`) reads and what the engine does with each value. When this document and the code disagree, the code is right and this document has a bug.

---

## Kit folder

A kit is a folder that holds one YAML kit file and the audio it references:

```
My Kit/
├── flamkit.yaml
├── cover.png              (optional)
└── Samples/
    ├── Kick/kick_v040_rr1.wav
    └── Snare/...
```

- The kit file must end in `.yaml` or `.yml` (any case). There is no JSON format.
- The plugin's kit browser opens only a file named exactly `flamkit.yaml`, or a folder that contains one. `flam-demo --kit` accepts any `.yaml`/`.yml` file or a folder. Variant files such as `flamkit-lite.yaml` therefore load in `flam-demo` but not from the plugin browser.
- Write UTF-8. FlamKit itself writes `\n` line endings.

## Example

```yaml
formatVersion: 1
name: "Studio Kit"
author: "Jane Drummer"
version: "1.0"
description: "Maple kit, close mics plus overheads."
coverImage: "cover.png"
tags: ["acoustic", "rock"]
channels:              # one entry per WAV channel, in WAV channel order
  - name: "Kick In"
  - name: "Snare Top"
  - name: "OH L"
  - name: "OH R"
settings:
  maxPolyphony: 64
  useRoundRobin: true
pieces:
  - name: "Kick"
    midiNote: 36
    articulations:
      - name: "Center"
        layers:
          - sampleFile: "Samples/Kick/kick_v040_rr1.wav"
            velocityMin: 0.0
            velocityMax: 0.5
          - sampleFile: "Samples/Kick/kick_v040_rr2.wav"
            velocityMin: 0.0
            velocityMax: 0.5
          - sampleFile: "Samples/Kick/kick_v110_rr1.wav"
            velocityMin: 0.5
            velocityMax: 1.0
  - name: "Hi-Hat Closed"
    midiNote: 42
    articulations:
      - name: "Closed"
        chokeGroup: 0
        layers:
          - sampleFile: "Samples/HiHat/closed_rr1.wav"
  - name: "Hi-Hat Open"
    midiNote: 46
    articulations:
      - name: "Open"
        chokeGroup: 0
        layers:
          - sampleFile: "Samples/HiHat/open_rr1.wav"
```

---

## Key reference

**Engine** says what reads the value: *engine* (affects playback), *UI* (shown only), *ignored* (parsed and stored, no effect anywhere), *metadata* (stored, not shown by the plugin). Keys not listed here are ignored without a warning.

### Top level

| Key | Type | Default | Rules | Engine |
|---|---|---|---|---|
| `formatVersion` | integer | `1` | 1 to `FLAMKIT_FORMAT_VERSION`; see [Format version](#format-version) | loader |
| `name` | string | none | **Required**, non-empty | UI (kit title) |
| `author` | string | `""` | | UI |
| `version` | string | `""` | The kit's own release number, free text. Not the format version. | UI (shown as "v…") |
| `description` | string | `""` | | metadata |
| `coverImage` | path | none | See [Paths](#paths). An empty value means no cover. | UI (kit browser card) |
| `tags` | list of strings | `[]` | Ignored unless it is a list | metadata |
| `channels` | list of maps | `[]` | See [Channels](#channels-and-audio-files) | UI (mixer labels) |
| `settings` | map | | See below | |
| `pieces` | list of maps | none | **Required**, at least one | engine |

Common keys that FlamKit does **not** read: `license`, `sampleRate`, `bitDepth`, `chokeGroups`. Put licensing in a `LICENSE` file next to the kit.

### `settings`

| Key | Type | Default | Rules | Engine |
|---|---|---|---|---|
| `maxPolyphony` | integer | `64` | Clamped to 1..128 | engine |
| `useRoundRobin` | boolean | `true` | See [Layer selection](#layer-selection) | engine |
| `masterGain` | float | `1.0` | | **ignored** (the plugin's master parameter sets level) |
| `defaultHumanization` | float | `0.0` | | **ignored** (the plugin's humanization parameter is used) |

### `pieces[]`

| Key | Type | Default | Rules | Engine |
|---|---|---|---|---|
| `name` | string | `""` | | UI |
| `midiNote` | integer | `60` | MIDI note 0..127. Not range-checked; other values never trigger. | engine |
| `articulations` | list of maps | none | **Required**, at least one. Only the first one plays. | engine |

### `pieces[].articulations[]`

| Key | Type | Default | Rules | Engine |
|---|---|---|---|---|
| `name` | string | `""` | | metadata |
| `chokeGroup` | integer | `-1` | 0..15 joins that group; any negative value means none. 16 and above load but do nothing. Write `-1`, not `null`. | engine |
| `attackTime` | float, seconds | `0.001` | Values below 0.001 play as 0.001 | engine |
| `holdTime` | float, seconds | `0.0` | | **ignored** (no hold stage) |
| `decayTime` | float, seconds | `0.1` | Values below 0.001 play as 0.001. Matters only when `sustainLevel` < 1. | engine |
| `sustainLevel` | float | `1.0` | Clamped to 0..1. **Use 1.0 for recorded drums** (see [Envelope](#envelope)). | engine |
| `releaseTime` | float, seconds | `0.05` | No audible effect; see [Note-off](#note-off-and-how-a-hit-ends) | **ignored** |
| `layers` | list of maps | none | **Required**, at least one | engine |

### `pieces[].articulations[].layers[]`

Each layer is one audio file. Velocity layers and round robins are both written as layers: round robins are layers with the same velocity range.

| Key | Type | Default | Rules | Engine |
|---|---|---|---|---|
| `sampleFile` | path | none | Needed in practice: a layer without one loads but plays silence | engine |
| `velocityMin` | float | `0.0` | 0..1, inclusive. Not validated. | engine |
| `velocityMax` | float | `1.0` | 0..1, inclusive. Not validated. | engine |
| `gain` | float | `1.0` | Linear multiplier, not clamped | engine |
| `roundRobinGroup` | integer | `0` | | **ignored** by playback. FlamForge writes it and shows it; it has no effect on which sample plays. |

### Value parsing

- Keys are case-sensitive.
- Types are strict. A value that cannot convert to its key's type fails the whole load with `YAML parsing error: ... bad conversion` and the line and column. For example `midiNote: 36.0` and `chokeGroup: null` both fail.
- Quoted numbers convert (`"36"` reads as 36). Integers follow yaml-cpp rules, so a leading zero means octal: `midiNote: 036` reads as 30.
- Booleans accept `true`/`false`, `yes`/`no` and `on`/`off`.
- Floats must be finite. YAML's `.nan`, `.inf` and `-.inf` fail the load with, for example, `flamkit.yaml line 19: gain is .nan, but it must be a finite number`. A value too large for a float, such as `1e39`, fails as a bad conversion.
- An empty or `~` string value reads as the literal text `null`. Omit the key, or write `""`.

---

## Paths

`sampleFile` and `coverImage` use the same rules.

- **Relative paths** are resolved against the folder that contains the kit file. Either `/` or `\` separates components, whichever OS wrote the kit, so a relative path cannot name a file or folder whose name contains `\` (possible on macOS and Linux). In a double-quoted YAML string a backslash must be doubled (`"Samples\\Kick\\a.wav"`). Prefer `/`.
- A leading `./` (or `.\`) is allowed and ignored. `..` is accepted, but a kit that points outside its own folder is no longer self-contained.
- On macOS and Linux a path that begins with `~` is a home directory (`~/Samples/a.wav`, `~user/Samples/a.wav`), not a relative path. A relative path whose first folder or file name starts with `~` must be written with a leading `./`, as in `./~takes/kick.wav`.
- **Absolute paths** load, because older FlamForge exports wrote them. They only work on the OS and machine that wrote them. A Windows `C:\...` path read on Linux or macOS is treated as relative and the file is not found.
- Match the case of file names exactly. Linux file systems are case-sensitive.

**What `FlamKitLoader::saveKit` writes.** Each sample or cover file inside the kit file's folder tree is written relative to that folder, with `/` separators and a leading `./` when the path starts with `~`, so the folder can be moved, zipped or shared. A file outside the tree, or one whose path inside it contains `\` on macOS or Linux, is written as its absolute native path (absolute paths keep `\` as part of the name), so the kit still loads on this machine, and the file is listed in `FlamKitLoader::getNonPortablePaths()` until the next `saveKit` call. saveKit never writes `../` paths, because they break as soon as the kit folder is moved on its own. FlamForge's exporter copies these files into `ExportResult::nonPortablePaths` and adds a warning to its message. FlamForge itself writes every sample under `<kit>/Samples/`, so its exports are always portable.

---

## Channels and audio files

- Formats: anything JUCE's basic formats read (WAV, AIFF, FLAC, Ogg Vorbis). MP3 is not supported. Official kits use 24-bit WAV.
- Each file can have its own sample rate. Its rate is read from the file and resampled to the host rate by linear interpolation.
- **Channel *i* of every file plays on mic channel *i*.** Up to 16 channels are used; any further channels are dropped. A mono file plays on channel 0 only and is not copied to the other channels, so every file in a multi-mic kit should have the full channel count.
- The engine sizes its channels from the widest file in the kit (at least 2).
- `channels[].name` labels the mixer strip for channel *i*. When the plugin editor loads a kit with a `channels` list, it makes one mixer strip per entry, so list exactly one entry per WAV channel, in WAV channel order. An entry without `name` is skipped, which moves every later label down by one channel. `channels[].index` is ignored; order is what counts.
- The first 100 ms of each file is held in memory and the rest streams from disk.
- The loader does not check that files exist. A missing or unreadable file is skipped while the kit loads, and a hit that selects it is silent. `flam-demo --kit <kit> --check` reports missing files.

---

## Playback

### Which piece plays

A MIDI note plays the **first** piece in file order whose `midiNote` matches. A later piece with the same note never plays. Only that piece's **first articulation** is used; the others are loaded, validated and counted, but nothing triggers them.

### Layer selection

Velocity `v` is the MIDI velocity divided by 127. The plugin's humanization parameter adds up to ±0.1 × amount, then clamps to 0..1.

1. Candidates are the layers with `velocityMin <= v <= velocityMax`. Both ends are inclusive, so a boundary shared by two ranges matches both.
2. If no layer matches, the layer or layers whose range is nearest to `v` are the candidates.
3. With `useRoundRobin: true`, one candidate is picked at random, excluding the last min(3, candidates − 1) samples played on that note. With `false`, the first candidate in file order always plays.

`roundRobinGroup` plays no part: every layer in range is in the pool.

### Level

A hit's level is `sample × gain × v × envelope`. Velocity therefore scales level linearly as well as choosing the layer, so a soft layer is also played quieter.

### Envelope

Each hit runs a JUCE ADSR built from the articulation: attack, then decay towards `sustainLevel`, then sustain. There is no hold stage, so `holdTime` is ignored. With `sustainLevel: 1.0` the envelope is only the attack ramp (at least 1 ms) and the recording plays as recorded. A lower sustain fades every hit to that level over `decayTime`, on top of the decay already in the recording. `flam-demo --list` warns about such kits.

### Note-off and how a hit ends

MIDI note-off is ignored: hits are one-shot and ring to the end of the sample. A voice stops early only when:

- **a choke group fires.** A hit whose articulation has `chokeGroup` g (0..15) releases every other sounding voice in group g over a fixed 40 ms.
- **the same note is retriggered.** A new hit on a note releases that note's earlier voices over a fixed 40 ms, so re-hitting a cymbal cuts its previous ring.
- **a voice is stolen.** When all `maxPolyphony` voices are busy, a voice is taken over and faded out over 10 ms.

None of these uses the articulation's `releaseTime`, and nothing else starts a release, so `releaseTime` has no audible effect. It is still read and written so that existing kits round-trip unchanged.

This is the decided behaviour. Until the engine rewrite lands, the engine still starts the articulation's release on note-off (`FlamEngine` → `VoiceManager::releaseNote`), so on those builds a short MIDI note cuts the hit after `releaseTime`.

---

## Validation

Loading fails, and `FlamKitLoader::getLastError()` explains why, when:

- the file is missing or empty, or its extension is not `.yaml`/`.yml`;
- it is not valid YAML, or its top level is not a map;
- `formatVersion` is malformed or newer than supported;
- any value has the wrong type, or a float is NaN or infinite (see [Value parsing](#value-parsing));
- `name` is missing or empty;
- there are no pieces, a piece has no articulations, or an articulation has no layers.

Nothing else is checked: MIDI note range, duplicate notes, velocity range order, gaps or overlaps, gain, file existence, and whether the channel count matches `channels`.

## What `saveKit` writes

`FlamKitLoader::saveKit` writes `formatVersion` first, then every key in the tables above, including the ignored ones, so a kit loads back with the same values. Strings are double-quoted, with `\`, `"`, line breaks, tabs and every other character YAML does not allow raw (control characters, `U+0085`, `U+2028`, `U+2029`, `U+FEFF`) written as escapes such as `\n` or `\u0001`. Floats are written with the fewest digits that read back as the same value. Paths follow the [Paths](#paths) rules. Comments, unknown keys, `channels[].index` and the keys FlamKit does not read (such as `license`) are not preserved.

`saveKit` checks the kit as the loader would, and writes nothing if the check fails. In particular it refuses a NaN or infinite number rather than writing a file that cannot be read back, and the error names the field, for example `Invalid kit data: pieces[0].articulations[0].layers[1].gain (piece "Snare") is not a finite number (it is NaN or infinite)`.

---

## Format version

`formatVersion` is a whole number, 1 or higher. A kit without it is version 1; every kit written before the key existed is version 1.

- A loader reads every version from 1 up to its `FLAMKIT_FORMAT_VERSION`.
- A newer version fails to load with a message naming both versions, for example: `flamkit.yaml uses kit format version 2, but this version of FlamKit reads kit format version 1 and older. Update FlamKit to load this kit.`
- A value that is not a whole number, or is below 1, fails to load (`... has an invalid formatVersion 1.5: it must be a whole number, 1 or higher`).
- FlamKit's writers write the current version: `saveKit`, FlamForge's exporter and `tools/flamkit_convert.py convert`. `flamkit_convert.py lite` keeps the version of the kit it reads and refuses a newer one.

### Compatibility policy

- **Bump the version** for any change that would let an older FlamKit load a new kit without an error but read or play it wrongly: removing or renaming a key, changing a key's meaning, units, range or default, or adding a key that a kit needs in order to play correctly.
- **Do not bump** for a new optional key whose absence keeps today's behaviour. Older loaders ignore unknown keys, so they still play such a kit correctly.
- A new loader keeps reading every older version, translating old meanings where needed, so existing kits never have to be edited.
- A bump changes `FLAMKIT_FORMAT_VERSION`, `FLAMKIT_FORMAT_VERSION` in `tools/flamkit_convert.py`, and this document, together.
