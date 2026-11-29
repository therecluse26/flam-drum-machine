# Kit sample-rate variants (44.1 kHz / 48 kHz) — runbook

Every official kit is published at its **native recording rate** (the master)
and at the other common session rate, derived **offline, once**, with the best
resampler available. The plugin downloads the variant that matches the session;
run-time conversion is only a fallback. There are no 96 kHz masters (see the
sample quality standards in `CLAUDE.md`).

The flow has three local steps and one manual step:

| Step | Tool | Network |
|---|---|---|
| 1. Derive the variant | `tools/kit_resample.py convert` (verifies itself) | none |
| 2. Measure it (optional, recommended) | `tools/kit_resample.py measure` | none |
| 3. Package it | `scripts/package_kit.py` | none |
| 4. Upload + index entry | `gh release upload` by a maintainer, edit `repo/index.json` | **manual** |

Requirements: Python ≥ 3.10 and an `ffmpeg` built with libsoxr
(`ffmpeg -buildconf | grep soxr` must print `--enable-libsoxr`). PyYAML is
optional; when present it cross-checks the kit-file scan.

---

## 1. Derive the variant

```sh
# MuldjordKit (stereo, 24-bit) -> 48 kHz. --include also copies the SFZ files.
python3 -I tools/kit_resample.py convert Resources/Kits/muldjord-kit \
    --rate 48000 -o ~/flam-variants/muldjord-kit-48k --include '*.sfz'

# DRSKit (13 channels, 32-bit float) -> 48 kHz. Converting the directory
# processes every flamkit*.yaml at its root, so flamkit.yaml (full) and
# flamkit-lite.yaml (a subset) are both rewritten and share one sample set.
python3 -I tools/kit_resample.py convert Resources/Kits/drs-kit \
    --rate 48000 -o ~/flam-variants/drs-kit-48k
```

What it does:

- Resamples every sample a kit file references, with ffmpeg + soxr:
  `aresample=48000:resampler=soxr:precision=33:cheby=1`, in double
  precision end to end (`aformat=sample_fmts=dblp` before and after). With
  `--resampler auto` (default) it falls back to the best swresample setup
  (`filter_size=256:phase_shift=14:exact_rational=1:cutoff=0.97`, Kaiser
  β = 12) only if soxr is missing, and says so.
- Keeps the channel count, channel order and sample format: 24-bit stays 24-bit
  PCM, 32-bit float stays float. Files already at the target rate are copied
  byte for byte.
- Copies licence, readme and attribution files, the cover image and any
  `--include` globs. It changes only the informational top-level `sampleRate`
  line of each kit file, or inserts one after `version:`. Comments, key order,
  unknown keys (`formatVersion`, …) and line endings are untouched. A kit file,
  sample or copied file that is a symlink resolving outside the kit directory
  is refused.
- Writes `flamkit-variant.json` (provenance: source rate, settings, kit gain,
  per-file facts, verification result) and tags every WAV with an ICMT comment.
  Running the tool on a derived variant is refused, because only a master is a
  valid source. It detects a variant from the manifest or from the tags.
- Is resumable: a rerun skips files whose source, settings and output are
  unchanged and still valid. `--force` redoes everything and `--dry-run`
  writes nothing. Runs `--jobs` files in parallel (default min(6, CPUs)).
- **Verifies** at the end. For each file it checks the channels, rate and format,
  that the duration is within one sample period of the exact value, and that no
  integer output reaches the full-scale codes. It prints a summary and exits
  non-zero on any failure. `kit_resample.py verify DIR` reruns only the
  verification.

### Overshoot (clipping) policy

A band-limited resample can raise inter-sample peaks above the master's peak.

- **Integer PCM (24/16-bit):** the tool measures every file's pre-quantization
  peak. If any file would reach full scale, it applies **one kit-wide gain** to
  every file of the kit. The gain is the smallest attenuation that keeps the
  worst file 4 LSB below full scale, rounded down to 0.001 dB. Relative levels
  between files and channels are unchanged. The gain is recorded as
  `kitGainDb` in the manifest. Use `--overshoot fail` to refuse instead.
  MuldjordKit needed −0.087 dB.
- **32-bit float:** never attenuated. Values above 0 dBFS are stored exactly
  and listed in the report (DRSKit: 12 files, max +0.063 dBFS). The engine
  mixes in float, so nothing clips there.

### Dither policy

- **24-bit output: no dither.** The output is rounded to nearest. The
  re-quantization error (≈ −150 dBFS rms) sits about 50 dB below the
  recordings' own noise floors (−97 … −125 dBFS), so TPDF would only add noise.
- **16-bit and 8-bit output: TPDF dither.**
- **Float output: no quantization by default.** `--float-grid-bits 24` (opt-in)
  rounds float output to the 24-bit grid so it deflates like the master. See
  "Archive size" below.

## 2. Measure (quality evidence)

```sh
python3 -I tools/kit_resample.py measure Resources/Kits/drs-kit ~/flam-variants/drs-kit-48k \
    --max-files 12 --json ~/flam-variants/drs-48k-measure.json
```

It reports the converter's own response and a round trip: the variant is
resampled back to the master rate and nulled against the master, both in band
(< 20 kHz) and on the interior (10 ms in from each edge).

Results from the prototype run on 2026-11-28 (ffmpeg 9.0.2, libsoxr):

| | MuldjordKit → 48k | DRSKit → 48k |
|---|---|---|
| Passband deviation, 20 Hz–20 kHz | 3.9e-10 dB | same converter |
| −0.1 dB / −3 dB points | 20.61 / 20.95 kHz | same |
| Image rejection | 208.7 dB | same |
| Round-trip residual, in band | −150 dBFS rms (24-bit floor) | −195 … −232 dBFS rms |
| Interior null, worst / median | −93.8 / −112.9 dB | ≈ −153 dB |
| Whole-file worst null | −64.8 dB (sample start) | −65.1 dB (sample start) |
| Conversion (6 jobs, warm cache) | 5.1 s + 6.3 s verify | 8.2 s + 5.1 s verify |
| Size, WAVs | 328.8 → 357.9 MB | 2659 → 2895 MB |

The whole-file figure is limited by the first ~3 ms of each sample. A
linear-phase filter rings slightly *before* a transient. Samples start
mid-transient with no pre-roll, so that pre-ringing (≤ −58 dBFS peak,
−105 dBFS rms below 16 kHz) is cut off at t = 0. This is inherent to any
linear-phase resampler on hard-trimmed samples and is inaudible in practice.

Engine check: `flam-demo --check` passes on both 48k variants. Per-piece
Main Mix peaks match the native kits on average (−0.05 dB Muldjord, −0.02 dB
DRS). Single cymbal rows differ by up to ±1.4 dB, because a sample peak
depends on where the sampling grid falls. True peaks agree: 1-RideR measures
−15.6 dBTP native and −15.7 dBTP at 48k.

## 3. Package

`scripts/package_kit.py` reproduces the old release flow locally. It stages
only the samples the chosen kit file references, plus licence, docs and
attribution files and the trimmed variant manifest. It then writes a
deterministic deflate-1 zip, splits it above 1900 MiB into `<name>.zip.NN.part`,
merges `<Kit>-SHA256SUMS.txt`, and prints the index entry
(`<name>.index-variant.json`). It refuses a variant whose verification did not
pass and any file that symlinks outside the kit directory, and it never touches
the network.

```sh
REL=https://github.com/therecluse26/flam-drum-machine/releases/download

python3 -I scripts/package_kit.py ~/flam-variants/muldjord-kit-48k \
    --depth full --name MuldjordKit-1.0-48k --folder MuldjordKit-48k \
    --include '*.sfz' --out-dir ~/flam-variants/dist/muldjordkit \
    --base-url $REL/kit-muldjordkit-v1.0/

DRS_ATTR='DRSKit by the DrumGizmo project (https://drumgizmo.org/),
licensed under CC-BY 4.0 (https://creativecommons.org/licenses/by/4.0/).

Packaged for FlamKit. See LICENSE.txt for full terms.'
for d in lite full; do
  kf=flamkit.yaml; [ $d = lite ] && kf=flamkit-lite.yaml
  python3 -I scripts/package_kit.py ~/flam-variants/drs-kit-48k --kit-file $kf \
      --depth $d --name DRSKit-2.1-48k-$d --folder DRSKit-48k \
      --attribution-text "$DRS_ATTR" --out-dir ~/flam-variants/dist/drskit \
      --base-url $REL/kit-drskit-v2.1/
done
```

Prototype output: `MuldjordKit-1.0-48k.zip` is 276,017,598 bytes,
`DRSKit-2.1-48k-lite.zip` is 1,073,098,058 bytes, and `DRSKit-2.1-48k-full`
is 2,721,612,161 bytes in two parts. Your checksums will differ, so always copy
them from the generated files, never from this page. Set `SOURCE_DATE_EPOCH`
to make repeated runs byte-identical.

**Archive size.** The resampled DRSKit floats use the full 24-bit mantissa, so
they deflate to ~94 % instead of the master's ~70 %. The master's floats are
mostly on the 24-bit integer grid. As a result the 48k full archive needs a
split, while the 44.1k one does not. `--float-grid-bits 24` at convert time
brings the lite archive from 1.07 GB down to 690 MB (≈ 1.75 GB full, no split)
at a −150 dBFS rms cost. It is not the default, because it re-quantizes a
float master. It is a maintainer's call.

**Pre-upload check.** Install each archive through the plugin's own client
code: the same join, SHA-256, entry-safety and extraction code
`RepositoryManager` runs. The check uses the files beside the snippet,
extracts them into `<dist>/install-check/`, and deletes the result afterwards:

```sh
FLAM_VARIANT_SNIPPET=~/flam-variants/dist/drskit/DRSKit-2.1-48k-full.index-variant.json \
  build/tests/flam-tests_artefacts/Debug/flam-tests "[release-archive]"
```

For a load test through the engine, use
`build/flam-demo_artefacts/Debug/flam-demo --kit <variant> --check --sr 48000`.

The old `~/.cache/flam-FLA99/build_release.sh` is not on disk any more;
`package_kit.py` replaces it. One deliberate difference: the published
`MuldjordKit-1.0.zip` contains all 370 WAVs in the source folder, while the
packager ships only the 240 that `flamkit.yaml` references. Leave the
published native assets as they are.

## 4. Upload and add the index entry (manual)

Done by a maintainer with release rights, after checking the three files in
each `dist/` folder.

```sh
gh release upload kit-muldjordkit-v1.0 ~/flam-variants/dist/muldjordkit/MuldjordKit-1.0-48k.zip
gh release upload kit-drskit-v2.1 ~/flam-variants/dist/drskit/DRSKit-2.1-48k-lite.zip \
    ~/flam-variants/dist/drskit/DRSKit-2.1-48k-full.zip.*.part
# The SHA256SUMS files now also list the 48k assets: replace the old ones.
gh release upload --clobber kit-muldjordkit-v1.0 ~/flam-variants/dist/muldjordkit/MuldjordKit-SHA256SUMS.txt
gh release upload --clobber kit-drskit-v2.1 ~/flam-variants/dist/drskit/DRSKit-SHA256SUMS.txt
```

The SUMS files written into `dist/` contain only what that run packaged. Before
you replace a published SUMS file, append the lines of the existing published
one, for example the 44.1k `DRSKit-2.1-lite.zip`/`-full.zip`.

Then add a `variants` array to the kit in `repo/index.json` (see the schema in
`FeatureSpecs/DistributedRepositories.md`). Paste each
`*.index-variant.json` as one element. Then add the native variants: their URL,
size and SHA-256 are already in the published SHA256SUMS file and on the release
page. Keep the top-level `downloadUrl`/`sizeBytes`/`checksumSha256`. Old plugin
builds read only those fields, so point them at the native default archive.

```json
{
  "id": "drskit",
  "name": "DRSKit",
  "version": "2.1",
  "license": "CC-BY-4.0",
  "nativeSampleRate": 44100,
  "downloadUrl": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-lite.zip",
  "sizeBytes": 724430780,
  "checksumSha256": "752ab27ce7c35f05b506c21af3e4d4249eba709a3c75b7d163cb3e62daf34d0e",
  "variants": [
    { "sampleRate": 44100, "depth": "lite",
      "downloadUrl": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-lite.zip",
      "sizeBytes": 724430780,
      "checksumSha256": "752ab27ce7c35f05b506c21af3e4d4249eba709a3c75b7d163cb3e62daf34d0e" },
    { "sampleRate": 44100, "depth": "full",
      "downloadUrl": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-full.zip",
      "sizeBytes": 1863377980,
      "checksumSha256": "24ff1014ff4f543e5825905d463ffcd718280197f132e5c0fb24ed01961e4c56" },
    { "sampleRate": 48000, "depth": "lite", "derivedFrom": 44100,
      "downloadUrl": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-48k-lite.zip",
      "sizeBytes": 1073098058,
      "checksumSha256": "<from DRSKit-2.1-48k-lite.index-variant.json>" },
    { "sampleRate": 48000, "depth": "full", "derivedFrom": 44100,
      "parts": [
        { "url": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-48k-full.zip.00.part",
          "sizeBytes": 1992294400, "checksumSha256": "<part sha>" },
        { "url": "https://github.com/therecluse26/flam-drum-machine/releases/download/kit-drskit-v2.1/DRSKit-2.1-48k-full.zip.01.part",
          "sizeBytes": 729317761, "checksumSha256": "<part sha>" } ],
      "sizeBytes": 2721612161,
      "checksumSha256": "<sha of the joined archive>" }
  ]
}
```

MuldjordKit takes the same shape with two `full` variants. The native one is
`MuldjordKit-1.0.zip`, 301,832,672 bytes, sha256
`bdf69f0562d6456339879cf7c656e4831b694be9e36e5d261e37436605067a1a`.

Order matters. With no rate preference the plugin picks the first **native**
variant, so listing `lite` first keeps the lite-default download policy. The
editor sets the preference to the session (host) rate, so in a 48 kHz session
it picks the first 48k variant. When a kit is installed only at another rate,
the Browse tab offers the session-rate variant in the depth already installed
("Get 48 kHz").

Check the edited index before you commit it:

```sh
python3 -I -c "import json,sys; json.load(open('repo/index.json'))" && \
  build/tests/flam-tests_artefacts/Debug/flam-tests "[repository]"
```

## Where variants land on disk

```
<userAppData>/FlamKit/kits/
  drskit/                    # pre-variant install (old plugin or legacy-only index entry)
  drskit@44100-lite/
    flamkit-install.json     # kitId, sampleRate, depth, nativeSampleRate, isNative, sha256, sourceUrl, kitFile
    DRSKit/flamkit.yaml
  drskit@48000-lite/
    flamkit-install.json
    DRSKit-48k/flamkit.yaml  # sampleRate: 48000
```

The variants of one kit never overwrite each other. `flamkit-install.json`
records the variant's rate and its relation to the native master.
`RepositoryManager::getInstalledVariants(id)` lists them all.

An install works in `kits/.partial/` (`<dir>-<tag>.zip` download, `.new`
staging, `.old` the install being replaced) and moves into place only when
complete. Cancelling (closing the editor) stops the download, the SHA-256 and
the extraction at their next chunk and leaves nothing behind. Each install
first sweeps `.partial`: an `.old` whose install is missing is put back, and
other entries are deleted once untouched for an hour, except those of installs
running in this process. The client refuses a download larger than the index
states (4 GiB if it states no size, since JUCE's zip reader has no ZIP64), an
archive that would unpack to more than 32 GiB or to more than the disk has
free, an entry that unpacks past its stated size, and a cover image over 8 MB.
Kit ids are compared ignoring case and are not namespaced per repository: the
first repository to list an id keeps it.

## Which variant a session plays

The plugin picks among the installed variants at load time:

- Loading (or restoring) an install plays its sibling with the same kit id and
  **depth** at the session rate, when that one is installed; otherwise the copy
  asked for. Depth is never switched. A kit without `flamkit-install.json`
  (your own kits, pre-variant installs) loads exactly as asked.
- A session saves the kit's identity (`kitId`, `depth`) next to its path, plus
  the variant's rate and the session rate. Opened on a machine with only the
  other rate installed, it plays that one (a 48 kHz project with only the
  44.1 kHz copy plays 44.1 kHz, and the reverse) rather than reporting the kit
  missing. Saving again keeps the same identity, so nothing flip-flops.
- Before the host's first `prepareToPlay()`, the saved session rate stands in
  for the host rate, so a session opens with the right variant in one load.
- When the host changes rate, the session switches to the sibling at the new
  rate in the background, if installed. Mixer settings stay as they are.
- The kit label shows the playing variant's rate ("DRSKit · 44.1 kHz"); its
  tooltip says when the session runs at a rate that is not installed.

To find a moved kit, the plugin also looks inside the kits directory above,
where each install keeps its kit one folder down (`kitindex::kitFilesBelow()`).
