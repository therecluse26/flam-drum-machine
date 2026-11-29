# FLAM Kit Format

A FLAM kit is a folder containing a `flamkit.yaml` file and the samples it references. The format is YAML only. The full specification, covering every key, its default and what the engine does with it, is [FeatureSpecs/FlamKitFormat.md](../../FeatureSpecs/FlamKitFormat.md). This page is a quick start.

## File Structure

```yaml
formatVersion: 1
name: Kit Name
author: Your Name
version: "1.0"
description: Kit description

channels:            # one entry per WAV channel, in WAV channel order
  - name: L
  - name: R

settings:
  maxPolyphony: 64
  useRoundRobin: true

pieces:
  - name: Kick
    midiNote: 36
    articulations:
      - name: Hit
        chokeGroup: -1
        sustainLevel: 1.0
        layers:
          - sampleFile: Samples/Kick/kick_soft_rr1.wav
            velocityMin: 0.0
            velocityMax: 0.4
          - sampleFile: Samples/Kick/kick_soft_rr2.wav
            velocityMin: 0.0
            velocityMax: 0.4
          - sampleFile: Samples/Kick/kick_hard_rr1.wav
            velocityMin: 0.4
            velocityMax: 1.0
            gain: 1.0
```

## Field Descriptions

### Kit Metadata
- `formatVersion`: Kit format version. Write `1`; a kit without it is read as version 1.
- `name`: Kit name shown in the UI. Required.
- `author`, `version`, `description`: Optional text. `version` is your kit's own release number.
- `coverImage`: Optional path to an image shown in the kit browser.

### Settings
- `maxPolyphony`: Maximum simultaneous voices (1-128, default 64)
- `useRoundRobin`: Pick a random layer from those in range, avoiding the last few played (default true). When false, the first matching layer always plays.
- `masterGain`, `defaultHumanization`: Read but ignored; the plugin's own parameters control level and humanization.

### Drum Pieces
- `name`: Display name for the drum piece
- `midiNote`: MIDI note number (0-127) that triggers this piece. If two pieces share a note, only the first plays.

### Articulations
Only the **first** articulation of each piece plays at present; any others are loaded but never triggered.

- `name`: Articulation name
- `chokeGroup`: Group 0-15 for mutually exclusive sounds (e.g. open/closed hi-hat). A hit stops every other sound in its group. Use -1 for none.
- `attackTime`, `decayTime`: Envelope times in seconds (minimum 0.001).
- `sustainLevel`: Envelope sustain level (0.0-1.0). **Use 1.0 for recorded drums.** A lower value fades every hit to that level over `decayTime`, on top of the decay already in the recording - a cymbal at 0.2 ends up 14 dB quieter than it was recorded. `flam-demo --list` warns about this.
- `holdTime`, `releaseTime`: Read but have no effect. Hits are one-shot: MIDI note-off is ignored and a hit rings to the end of its sample unless it is choked, retriggered or its voice is stolen.

### Sample Layers
Each layer is one audio file. Round robins are layers with the same velocity range.

- `sampleFile`: Path to the audio file, relative to the kit file. Use `/` between folders (`\` also works).
- `velocityMin`, `velocityMax`: Velocity range for this layer (0.0-1.0, both ends inclusive)
- `gain`: Layer volume multiplier (default 1.0)
- `roundRobinGroup`: Informational only (FlamForge writes it); it does not affect which sample plays.

## Sample File Organization

```
MyKit/
├── flamkit.yaml
└── Samples/
    ├── Kick/
    │   ├── kick_soft_rr1.wav
    │   ├── kick_soft_rr2.wav
    │   └── kick_hard_rr1.wav
    ├── Snare/
    │   └── ...
    └── ...
```

The plugin's kit browser opens a folder containing `flamkit.yaml`, or a file with exactly that name.

## Best Practices

1. **Velocity Layers**: Cover 0.0-1.0 without gaps; adjacent layers can share a boundary value
2. **Round Robin**: Provide 2-4 samples per velocity range to avoid the "machine gun" effect
3. **Sample Format**: 24-bit WAV at 44.1 or 48 kHz. Every file in a multi-mic kit should have the full channel count: channel N of each file plays on mic channel N, and a mono file plays on the first channel only. Record at one rate and publish the other as a derived variant; see [docs/kit-sample-rate-variants.md](../../docs/kit-sample-rate-variants.md).
4. **Choke Groups**: Put open and closed hi-hats in the same choke group (e.g. group 0)
5. **Envelopes**: Leave `sustainLevel` at 1.0 so samples play as recorded
6. **Relative Paths**: Keep every sample inside the kit folder and use relative paths, so the folder can be moved or shared. Check a kit with `flam-demo --kit MyKit --check`, which reports missing files.

## MIDI Note Reference (GM Standard)

- 36: Kick
- 38: Snare
- 42: Hi-Hat Closed
- 46: Hi-Hat Open
- 41: Floor Tom
- 43/45: Low/Mid Tom
- 47/48/50: Mid/High Tom
- 49/52/55/57: Crash Cymbals
- 51/53/59: Ride Cymbals
