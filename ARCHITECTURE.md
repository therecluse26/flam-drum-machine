# FlamKit Architecture

> **Living document.** Every code change that affects module boundaries, threading, or the audio signal path must update the relevant section. File paths and class names here must match the actual `/Source` tree — phantom classes are not permitted.

---

## Status Taxonomy

Every subsystem in this document carries one of three tags:

| Tag | Meaning |
|-----|---------|
| ✅ **Implemented & integrated** | In the live signal/control path; changes here affect production audio |
| 🟡 **Built but not integrated** | Code compiles and links; not wired into the active signal path |
| 🔵 **Planned** | Specced in `FeatureSpecs/` or this doc; no production code yet |

**Why this matters:** The README roadmap marks several items `[x]` done that are partial or stubbed. Do not trust checkmarks without verifying against this taxonomy.

---

## 1. System Overview

FlamKit is a multi-format audio plugin (VST3 / AU / AAX / Standalone) and headless CLI renderer built on JUCE 8. The production signal path is:

```
DAW MIDI → FlamAudioProcessor::processBlock()
             └─ FlamEngine::processBlock()
                  ├─ MIDI events → VoiceManager::triggerNote()
                  └─ VoiceManager::renderNextBlock()   ← voices → internalBuffer (N-ch)
             └─ Mixer::process()                        ✅ per-channel routing + FX (FLA-72)
                  ├─ per-channel strip: vol / pan / solo / mute / EQ / saturation / compressor
                  └─ master section: vol / EQ / saturation / compressor / limiter
             └─ DAW output buses (stereo Main Mix + 16 mono individual buses)
```

**CLI renderer (`flam-render`) uses the same path** (FLA-72): `FlamEngine → internalBuffer → Mixer::process() → stereo Main Mix`. This means the offline render and the plugin produce identical audio given the same Mixer settings.

**Golden test alignment (FLA-72):** `GoldenRenderTest` was updated in FLA-72 to route through `Mixer` identically. The committed golden (`Tests/Fixtures/goldens/golden_render.f32`) was regenerated intentionally — the old golden captured pre-Mixer audio from before FLA-70 cleared the legacy stereo output. The new golden captures the actual production-path audio.

**Note on `AudioProcessorGraph` inheritance:** `FlamEngine` (`Source/Core/FlamEngine.h:20`) extends `juce::AudioProcessorGraph`, but the current `processBlock()` override **does not use the graph node system** — it drives `VoiceManager` directly. The graph inheritance is retained for future modular routing (e.g. per-channel FX nodes). Do not assume the JUCE graph is active.

---

## 2. Module Map

```
Source/
├── CLI/
│   └── FlamRender.cpp          ← Headless offline renderer entry point ✅
├── Core/
│   ├── FlamEngine.h/.cpp       ← Top-level audio engine (AudioProcessorGraph subclass) ✅
│   ├── VoiceManager.h/.cpp     ← Voice pool (128), round-robin, choke groups ✅
│   ├── SampleVoice.h/.cpp      ← Single playing voice (ADSR, copy-with-gain, streaming) ✅
│   ├── SampleStreamingManager.h/.cpp  ← Hybrid preload+disk streaming, disk workers ✅
│   ├── SampleRateConverter.h/.cpp     ← Polyphase windowed-sinc rate conversion, two tiers ✅
│   ├── ConvertedSampleCache.h/.cpp    ← Bounded cache of whole converted samples ✅
│   └── Mixer.h/.cpp            ← Per-channel mixer with FX chain (16 buses) ✅
├── DSP/
│   ├── TenBandGraphicEQ.h/.cpp ← 10-band graphic EQ (octave-spaced peaking bands) ✅ (via Mixer)
│   ├── SaturationProcessor.h/.cpp  ← Soft-clip saturation ✅ (via Mixer)
│   ├── CompressorProcessor.h/.cpp  ← Compressor, channels linked ✅ (via Mixer)
│   ├── LimiterProcessor.h/.cpp ← Brick-wall limiter, channels linked ✅ (via Mixer, master only)
│   └── IRConvolver.h/.cpp      ← Convolution reverb — deferred to v1.1 (FLA-83) 🔵
├── Formats/
│   └── FlamKitLoader.h/.cpp    ← flamkit.yaml (YAML) + .json parser ✅
├── Plugin/
│   ├── PluginProcessor.h/.cpp  ← JUCE plugin entry; owns FlamEngine + Mixer + kit session ✅
│   ├── KitLifecycle.h/.cpp     ← Kit loading/restore worker, session state, mixer reconfiguration ✅
│   ├── KitSession.h/.cpp       ← KitReference, kit search, library settings (kitPaths/lastLoadedKit) ✅
│   └── PluginEditor.h/.cpp     ← Plugin UI (drum pads, tabs, kit browser window) ✅
└── UI/
    ├── ChannelStripComponent.h     ← Per-channel fader/pan/mute/solo + FX button ✅
    ├── CompressorEditorComponent.h ← Compressor parameter panel ✅
    ├── EQEditorComponent.h         ← EQ band editor ✅
    ├── FXButtonComponent.h         ← FX toggle button ✅
    ├── LevelMeter.h                ← RMS level meter (Timer-driven) ✅
    ├── LimiterEditorComponent.h    ← Limiter parameter panel ✅
    ├── MasterChannelStripComponent.h ← Master fader/level/compressor strip ✅
    ├── MixerPanel.h                ← Mixer panel container ✅
    ├── PeakMeter.h                 ← Peak+clip indicator ✅
    ├── RotaryKnob.h                ← Custom knob component ✅
    ├── SaturationEditorComponent.h ← Saturation parameter panel ✅
    └── VerticalFader.h             ← Custom vertical fader ✅
```

**Classes that appear in the README but do not exist in `/Source`:**
`MultiChannelRouter`, `HybridStreamingLoader`, `KitBrowser`, `RoutingMatrix` — do not reference these in code or issues; use the real class names above.

---

## 3. Core Engine

### FlamEngine (`Source/Core/FlamEngine.h`, `FlamEngine.cpp`) ✅

Pure multichannel voice renderer (FLA-70). Owns:

| Member | Type | Role |
|--------|------|------|
| `voiceManager` | `unique_ptr<VoiceManager>` | Voice pool + kit state |
| `kitLoader` | `unique_ptr<FlamKitLoader>` | Loads `flamkit.yaml` / `.json` |
| `internalBuffer` | `AudioBuffer<float>` | Multi-channel render scratch (N channels) |
| `humanization` | `atomic<float>` | Velocity jitter amount (0–1) |
| `latencyCompensation` | `atomic<int>` | Latency offset in samples |
| `inputLevel` / `outputLevel` | `atomic<float>` | Level metering (read by UI) |

`processBlock()` sequence (audio thread):
1. `internalBuffer.clear()`. The block is clamped to the size `prepareToPlay()` allocated; nothing resizes.
2. Walk the `MidiBuffer`: render voices up to each event's sample position, then apply the event (`handleMidiEvent()` → `VoiceManager::triggerNote()` with offset 0). A note-on at offset k sounds at k, and the choke, retrigger release or steal fade it causes starts at k too. Output does not depend on the host block size.
3. Render the rest of the block.
4. `buffer.clear()` — zero the legacy stereo output buffer; callers use `getMultiChannelBuffer()`

MIDI note-off is ignored: drum hits are one-shot (`VoiceManager::releaseNote()` remains for explicit callers). `setNonRealtime(bool)` (an `AudioProcessor` override; the plugin passes its per-block verdict, `KitLifecycle::blockRendersOffline`, and `flam-render` passes true) makes rendering wait for streamed data, so a bounce is complete and deterministic. `getStreamUnderrunCount()` counts realtime underruns.

A non-realtime block starts (`VoiceManager::BlockScope`, before step 1) by waiting, holding no lock, for a kit load or rate rebuild in progress, so a bounce right after one plays every note: up to `setNonRealtimeKitWaitMs(int)` (default 120 s; 0 or less disables it, for a host wrapper that waits itself, as the plugin's `KitLifecycle::waitForOfflineRender` does). It gives up at most once per request: after a timeout (`getKitWaitTimeoutCount()`) the following blocks don't wait until another load, clear or rebuild starts. Then it sets one disk deadline for the whole block. A real-time block never waits for either.

All post-render processing (EQ, compression, gain, mixing) lives in `Mixer::process()`, called by `PluginProcessor` and `flam-render` after this method returns.

### VoiceManager (`Source/Core/VoiceManager.h`, `VoiceManager.cpp`) ✅

Manages the voice pool and kit metadata.

- `MAX_VOICES = 128`, `MAX_CHOKE_GROUPS = 16`
- Active polyphony limit: `maxActiveVoices` atomic (default 64)
- Voice allocation: linear scan via `findFreeVoice()` + LRU stealing. A stolen voice is swapped into one of 8 fade-overflow slots (`TOTAL_VOICE_SLOTS = 136`) and ramps out over 10 ms.
- **One-shot hits:** a voice plays its whole sample. Only a choke, a same-note retrigger (40 ms quick release) or a steal stops it early; each of these also lowers the voice's stream end so the disk stops fetching what won't play.
- **Choke groups:** when a new note triggers a choke group, `handleChokeGroup()` stops all voices in that group except the new one
- **Round-robin:** per-MIDI-note `RecentSampleHistory` (ring buffer, 10 entries) prevents immediate repetition; `findBestLayer()` picks a random layer among the velocity-matching ones not recently played, falling back to the nearest layer. It allocates nothing (count, then walk to the k-th candidate).
- **Kit loading:** `loadKit(unique_ptr<DrumKit>)`, called via `FlamEngine::loadKit(File)` from the processor's kit-session worker (`KitLifecycle`, §9), swaps the kit under `voiceLock` (after silencing every voice), then a joinable loader thread reads each layer's preload at the host rate (converted with the best tier when the file's rate differs), sizes the stream pool and installs one converter pair per differing source rate (`installStreaming()`), and publishes the preloads under `voiceLock`. The old kit is destroyed only after the disk workers have been quiesced (`retireKit()`).
- **Host rate change:** `prepareToPlay()` at a new rate stops any load, closes every voice, empties the converted-sample cache and sets `preloadRate = 0`, then relaunches the loader to rebuild every preload at the new rate. `triggerNote()` starts nothing while `preloadRate` differs from the host rate, so during the rebuild the kit is silent; it never plays the old preloads at the wrong pitch. The rebuild replaces each layer's preload as it converts it, so the old and new preloads coexist one layer at a time, not as two whole sets. Same rate: nothing is redone.
- **Readiness:** every load, clear and rebuild is a kit request (`KitRequest`, from `beginKitRequest()`), started before anything slow (parsing the kit file) and before the previous load is stopped, and ended when it publishes or is cancelled. `isKitLoaded()` is true only while no request is pending, so it never reads true between a request's start and its publish; `getKitReadyGeneration()` counts the moments the last pending request ended (read it before a request and wait for it to grow), and `waitForKitReady(ms)` waits on a condition variable.
- **Cache retirement:** a kit swap, clear or rate change unpublishes the converted-sample cache under the service lock and `voiceLock` together (so worker 0 can't publish in between), and every cache entry carries the kit/rate epoch it was filled for: a fill that began before the change is dropped, never listed. `ConvertedSampleCache::reset()` empties the published table under `voiceLock` before freeing anything.
- **SpinLock:** `voiceLock` serialises everything that touches voices or stream slots: `renderNextBlock`, `triggerNote` (audio thread, and message thread for UI pads), `releaseNote`, kit swap, preload publishing and the cache's published table. Nothing that holds it allocates, frees or does I/O. A non-realtime render holds it while it waits for the disk, so the message thread only tries it (`triggerNoteFromControl()`): a pad hit is dropped and counted (`getDroppedControlCount()`) at once while a render waits for the disk, or after 50 ms (`CONTROL_LOCK_TIMEOUT_MS`) of a busy lock. Dropped, not deferred: a deferred hit would land at an arbitrary point of the bounce.
- `offlineMode` (`flam-render`, `flam-demo -o`): preloads whole samples (up to 30 s) and implies non-realtime rendering.

### SampleVoice (`Source/Core/SampleVoice.h`, `SampleVoice.cpp`) ✅

Renders a single playing sample voice. Each `VoiceManager::Voice` owns one `SampleVoice`.

- ADSR envelope per `Articulation` (attack/hold/decay/sustain/release)
- Hybrid playback: reads `preloadBuffer` (first 100 ms in RAM, at the host rate), then its own ring in `SampleStreamingManager`, also at the host rate. A converted sample the cache holds whole plays from the cache entry instead and opens no stream. Each `SampleVoice` is bound to one ring slot for life, so the ring travels with it into a fade slot.
- Block-based copy-with-gain: per-sample gains (velocity × ADSR × steal fade) go into a scratch buffer, then `FloatVectorOperations::addWithMultiply` over contiguous preload, cache or ring spans. There is no interpolation on the audio thread at any rate. Positions and lengths are host frames: a file of S frames lasts `ceil(S × L / M)` host frames (`RateRatio::targetLengthOf`).
- The voice ends at the earliest of: source end, release end, steal-fade end. Late streamed frames play as silence (realtime) and the rest of the hit stays time-aligned; in non-realtime mode the voice waits for them.

### SampleRateConverter (`Source/Core/SampleRateConverter.h`, `SampleRateConverter.cpp`) ✅

Polyphase Kaiser-windowed-sinc conversion for one rate pair and tier, self-contained (no dependency).

- **Exact ratio:** rates are compared at 1 mHz and reduced to M/L (44.1 → 48 kHz is 147/160). Target frame h sits at source position h·M/L, computed in integers, so nothing drifts. Ratios with L ≤ 1024 use an exact table (one row per phase); others interpolate linearly between rows of a finer table.
- **Stateless:** each target frame is computed from the source alone, with zero group delay. Preload, tail and cache conversions of the same sample agree frame for frame however they are chunked, which makes the preload/tail seam exact and non-realtime renders block-size invariant.
- **Tiers:** `best` (120 dB Kaiser, stopband at the lower Nyquist; preloads, cache, non-realtime tails) and `realtime` (96 dB, transition band allowed to alias only above 20 kHz; tails during live playback). Passband edge 20 kHz (scaled down for rates below 44.1 kHz).
- **Deterministic:** the table is built with basic IEEE operations, sqrt and its own sin/Bessel; the dot product has a fixed order; `SampleRateConverter.cpp` is compiled with floating-point contraction off. Output is bit-identical across compilers and optimisation levels (pinned by `[resampler][determinism]`).

### ConvertedSampleCache (`Source/Core/ConvertedSampleCache.h`, `ConvertedSampleCache.cpp`) ✅

Whole samples converted to the host rate, for the layers hit most often; used only for samples whose rate differs from the host's.

- **Budget:** 32 MiB by default (`setBudget()`), counting published, filling and evicted-but-playing entries; one entry ≤ a quarter of it; at most 64 entries.
- **Policy:** a layer becomes a candidate after 2 hits. Eviction takes the fewest hits, then the least recently hit; a candidate must outrank every entry it evicts. Hit counts halve every 512 hits.
- **Threads:** `acquire()`/`release()` run under `voiceLock` and never allocate or block (hits go through an `AbstractFifo`). Disk worker 0 maintains and fills it (best tier, 4096 frames per step, only when no ring needs data) and only ever `tryEnter`s `voiceLock`. An evicted entry is freed only once no voice plays it. `unpublishAll()` and `reset()` run only with the maintenance side idle (the streamer's service lock held).
- **Failed files:** a fill whose file can't be opened or read is abandoned and its layer tried again after `RETRY_AFTER_MS = 1000`, never marked failed for good.
- **Stats:** `getStats()` (bytes, budget, entries, retired, hits, fills, evictions, abandoned) for tests and metering.

### SampleStreamingManager (`Source/Core/SampleStreamingManager.h`, `SampleStreamingManager.cpp`) ✅

A fixed pool of per-voice read-ahead rings, the disk workers that fill them (`DEFAULT_DISK_WORKERS = 2` threads, priority `high`), and the converted-sample cache.

- `PRELOAD_MS = 100` — 100 ms of each sample preloaded into `SampleLayer::preloadBuffer`, in host frames
- **Pool:** one ring per voice slot (136), `RING_FRAMES = 16384` frames (~370 ms at 44.1 kHz) × the kit's widest streamed channel count. A 13-channel kit reserves 832 KiB per voice, 110.5 MiB in total; a stereo kit 17 MiB. The pool is allocated (not zeroed) on the kit-load thread, only when the kit's width changes. Pages are touched only by slots that actually stream, so the resident set follows the polyphony in use.
- **Per-slot state** is atomics only: write head (stream generation | frame, published by a CAS), read floor, stream end, and a `claimed` flag. The consumer (`SampleVoice` under `voiceLock`) opens, limits and closes streams; the worker that has claimed a slot is its only writer of ring data.
- **Disk workers:** each pass claims the unclaimed slot with the least runway (buffered time ahead of its playhead) and writes 1024–4096 host frames from `max(written, readFloor)` up to `min(streamEnd, readFloor + RING_FRAMES)`. When the file's rate differs it reads the source range those frames need (including the filter's history and look-ahead; frames outside the file read as zeros) and converts into the ring. It never writes past what the voice will play, skips data that is already late, and discards a read whose stream was closed or reopened meanwhile. Idle, a worker waits 2 ms while streams are open, backs off 2 → 4 → 8 → 16 ms while none is, and waits 1 s with no kit. A waiting non-realtime render, a new pool or the end of a `ServiceLock` wakes it at once; the audio thread never signals (that takes a lock), so a hit after a quiet spell is seen within 16 ms, well inside its 100 ms preload. Each worker has its own scratch buffers and `serviceMutex`; `ServiceLock` takes all of them.
- **Open files:** one reader pool per instance, shared by the workers, of at most `MAX_OPEN_FILES = 32` open sample files (it was a 64-entry LRU per worker, up to 128). A worker holds one reader at a time, so the others only save re-opening (open and header parse: tens of microseconds, against a few hundred for a 4096-frame multichannel read); 32 keeps a groove's ringing files open while three instances stay inside macOS's default soft limit of 256 descriptors. Idle readers are evicted least recently used first, and files are opened outside the pool's mutex. A file that fails to open closes the idle readers and tries once more; after that the stream is retried on later passes with backoff (20 ms doubling to 1 s), so a full descriptor table or a slow network share is not a permanent failure (`getReadFailureCount()`).
- **Tail tier:** `realtime` during live playback, `best` when rendering non-realtime (`setTailQuality()` can force either), latched when the stream opens: a render-mode change mid-hit doesn't switch a tail's tier, or its seam. A realtime tail crossfades from the best tier (which made the preload) to the realtime tier over its first `SEAM_FRAMES = 1024` frames; a best tail continues the preload exactly. Realtime and non-realtime renders therefore differ slightly: below 20 kHz only by the tiers' passband ripple (measured under 1.5e-4 dB, so under 2e-5 of the signal), and above 20 kHz by how much of the band up to the lower Nyquist each tier keeps. Each is block-size invariant.
- **Matched rates:** the slot's converter pointer is null and the read is the plain one, so nothing is added: output is bit-identical to the unconverted engine.
- **Capacity** (Release, Ryzen 7840HS, 13-channel voices at 44.1 → 48 kHz, paced like a sound card): ~1.3% of a core per voice; one worker underruns past ~75 voices, two carry 128 voices at 1.67 cores. Matched rates: 0.12% per voice.
- **Non-realtime:** `waitForFrames()` wakes the workers and waits on an event they signal after each read. Every wait in one block shares the block's deadline (`NON_REALTIME_TIMEOUT_MS = 60000`, set once per block), so a stalled disk costs a block one timeout however many voices wait, and a stream that timed out is not waited for again (`getWaitTimeoutCount()`, surfaced as `FlamEngine::getStreamWaitTimeoutCount()`). A stream whose file failed `NON_REALTIME_GIVE_UP_FAILURES = 8` times in a row (about 2.3 s of backoff) is given up and plays silence. It also gives up at once when a `ServiceLock` is wanted, so a kit swap can't stall behind it.
- `getUnderrunCount()` — times a voice needed frames that had not arrived. `getSourceFramesRead()`, `getWorkerCpuSeconds()`, `getNumConverters()`, `getNumOpenFiles()`, `getReadFailureCount()`, `getWorkerPassCount()`, `hasWaitingConsumers()` — for tests and benchmarks; `setWorkersPaused()` and `setNonRealtimeTimeoutMs()` are test hooks.

---

## 4. Real-Time Safety Rules (The Contract)

These rules apply to **every code path reachable from `processBlock()`**. Violations are correctness defects, not style issues. PRs that add RT violations must not be merged.

### Hard prohibitions on the audio thread

| Prohibited | Why | Allowed alternative |
|-----------|-----|---------------------|
| `new`, `delete`, `malloc`, `free` | Heap allocation can block indefinitely | Pre-allocate in `prepareToPlay()` |
| `std::mutex`, `std::unique_lock`, `std::lock_guard` | May block or make OS calls | `juce::SpinLock` (RT-safe spin) or lock-free atomics |
| `juce::CriticalSection` | OS mutex — may block | `juce::SpinLock` |
| File I/O, `fopen`, `juce::File::read*` | Kernel I/O, unbounded latency | Background thread + lock-free queue |
| `juce::Thread::sleep()`, `std::this_thread::sleep_for()` | Blocks the audio thread | Never; restructure as state machine |
| `throw` / exceptions | May allocate | Use return codes / `juce::Result` |
| Logging (`DBG()`, `std::cout`) — in release builds | May allocate / flush | Conditional on `JUCE_DEBUG` only |
| Dynamic `std::vector` resize or `push_back` (may reallocate) | Heap allocation | Pre-size vectors in `prepareToPlay()` |

### Required patterns

- **Pre-allocate in `prepareToPlay()`:** All buffers, filter state, FX chain state sized there. `processBlock()` must work with pre-allocated memory only.
- **Atomics for UI↔audio communication:** All parameters bridged via `std::atomic<T>` or `juce::Atomic<T>`. UI thread writes; audio thread reads with `memory_order_relaxed` for meter values, `memory_order_acquire/release` for control signals.
- **Lock-free handoff between threads:** atomics with acquire/release (see `SampleStreamingManager`'s per-slot write head and read floor), or `juce::AbstractFifo` + a fixed-size array. Never pass `std::queue` or `std::deque` across thread boundaries without locking.
- **SpinLock scope:** `VoiceManager`'s `voiceLock` is held for voice rendering and voice mutation, never for allocation, freeing or I/O. The kit-load thread publishes by pointer swap under it and frees the old object after releasing it.
- **Tests:** `tests/AudioThreadAllocations.*` counts heap calls made inside `processBlock()` (on glibc by interposing every allocation entry point, `aligned_alloc`, `posix_memalign` and aligned `operator new` included; under the sanitizers through their malloc/free hooks, which under TSan see an `aligned_alloc` or `posix_memalign` only when it is freed); the streaming tests require zero. `Source/Core/RealtimeProbe.h` (compiled in only with `FLAM_RT_PROBES=1`, the test target) counts blocking waits and sample-file opens made on a render thread; the tests require zero for real-time rendering, matched or converted, streaming or underrunning.

### Current known violations

- `VoiceManager::waitForKitLoaded()` / `waitForKitReady()` block on a condition variable — **test/CLI use**, plus the plugin's offline-block wait (`KitLifecycle::waitForOfflineRender()`, §9), which calls `waitForKitReady()` in short slices in non-realtime blocks only. Never from a real-time block.
- Non-realtime rendering blocks the audio thread on disk data and on a kit load in progress by design (`setNonRealtime(true)`, offline bounce only), each bounded (see FlamEngine and SampleStreamingManager above).

---

## 5. Threading Model

| Thread | Owner | Priority | Communicates via |
|--------|-------|----------|-----------------|
| Audio thread | DAW / JUCE | Realtime | Renders under `voiceLock`; reads ring frames below each slot's published write head |
| Disk workers (2) | `SampleStreamingManager` | High | Fill and convert rings; per-slot atomics and a `claimed` CAS; each holds its own `serviceMutex` around a read. Worker 0 also maintains the converted-sample cache, only `tryEnter`ing `voiceLock` |
| Kit-session worker | `FlamAudioProcessor::KitLifecycle` (one `std::thread` per processor, joined in its destructor) | Normal | Request queue + `sessionMutex`/condition variables; calls `FlamEngine::loadKit()`/`clearKit()`; rebuilds the mixer under `suspendProcessing()` (real time) or the callback lock (offline) |
| Kit-load thread | `VoiceManager::loaderThread` (started by `loadKit()`, or by `prepareToPlay()` at a new rate) | Normal | Converts and publishes preloads under `voiceLock`; swaps the stream pool and converters under `ServiceLock` + `voiceLock` |
| UI / message thread | JUCE message loop | Normal | `triggerNote()` for pads (tries `voiceLock`; dropped while a bounce waits for the disk); writes atomics read by audio thread; reads meter atomics; requests kit loads via `FlamAudioProcessor::loadKit()` and listens for its change messages (§9) |

**Lock order:** `loadMutex` → `SampleStreamingManager` service lock → `voiceLock`. The audio thread takes only `voiceLock`; nothing that holds `voiceLock` takes the other two. `readyMutex` (the kit-request count) is a leaf: nothing else is taken while it is held, and a non-realtime block waits on it holding no lock.

**State ownership rules:**

- `voices` vector and stream-slot consumer state in `VoiceManager` — guarded by `voiceLock` (SpinLock), so each slot has one consumer at a time
- `currentKit` in `VoiceManager` — swapped under `voiceLock`; layer preloads are published under `voiceLock`; the old kit is freed off the audio thread after the disk workers are quiesced
- `preloadRate` in `VoiceManager` — the rate the published preloads are at, under `voiceLock`; `triggerNote()` plays only when it equals the host rate
- All DSP parameters (`std::atomic<float/bool>`) — written by UI thread, read by audio thread
- Peak/level meters (`std::atomic<float>` in Mixer channels, `LevelMeter.h:156`, `PeakMeter.h:174`) — written by audio thread, read by UI timer
- Mixer channel layout (`Mixer::channels`) — rebuilt only by the kit-session worker (or an offline `processBlock`) while no block can run; `Mixer::channelsLock` (`ReadWriteLock`) guards it against UI/state readers, which take the read lock; `Mixer::process()` takes no lock and reads the channel count from an atomic
- Kit session (current kit, status, reference, pending mixer state) — owned by `KitLifecycle`, guarded by `sessionMutex`; the editor reads it only through `FlamAudioProcessor::getKitSnapshot()`
- Lock order, outermost first: processor callback lock → `mixerConfigMutex` → `sessionMutex` → `Mixer::channelsLock`. The host wrapper holds the callback lock around every block (standard JUCE); the worker takes it only for the instant `suspendProcessing()` needs to flip its flag. A real-time `processBlock` takes none of the other three; an offline one may, to finish a pending kit load or wait for the engine's preload rebuild (§9)

**Lock-free FIFO protocol (`AbstractFifo`):**

```
// Writing (streaming thread):
int start1, size1, start2, size2;
fifo.prepareToWrite(1, start1, size1, start2, size2);
if (size1 > 0) queue[start1] = data;
fifo.finishedWrite(size1 + size2);

// Reading (audio thread):
int start1, size1, start2, size2;
fifo.prepareToRead(1, start1, size1, start2, size2);
if (size1 > 0) result = std::move(queue[start1]);
fifo.finishedRead(size1 + size2);
```

---

## 6. Audio/Mixer Pipeline

### Production signal path ✅

```
FlamEngine::processBlock()
  → internalBuffer (N-channel, kit-defined — pure voice rendering, no EQ/compression)
Mixer::process(internalBuffer, allOutputBuses, numSamples)
  ├─ per-channel strip (mono): solo/mute → EQ → saturation → compressor → vol → pan
  │    MainMix channels: summed into stereo output (allOutputBuses[0..1])
  │    Bus channels: copied unprocessed to their mono bus (allOutputBuses[2..N+1])
  └─ master section: EQ → saturation → compressor → limiter → masterVolume
  → DAW output: stereo Main Mix (channels 0–1) + up to 16 mono buses (channels 2–17)
```

`Mixer::process()` is called by both `PluginProcessor::processBlock()` (plugin) and `flam-render` (CLI) after `FlamEngine::processBlock()` fills `internalBuffer`. This ensures offline renders and plugin output are sample-identical given the same Mixer settings.

### Mixer ✅

`Mixer` (`Source/Core/Mixer.h`) is owned by `PluginProcessor` as `perChannelMixer`. It provides:

- `setNumChannels(int n, vector<String> names)` — configures N channel strips (1–16) from kit metadata
- Per-channel `OutputDestination` enum: `MainMix` or `Bus1`–`Bus16`
- Per-channel FX chain order (Main Mix channels, on a mono buffer): `TenBandGraphicEQ` → `SaturationProcessor` → `CompressorProcessor`. There is no per-channel limiter.
- Per-channel atomics: volume, pan, solo, mute, peak level, clip detection
- Master bus: volume, peak atomics + full FX chain on the stereo Main Mix (`TenBandGraphicEQ` → `SaturationProcessor` → `CompressorProcessor` → `LimiterProcessor`)

Every processor processes exactly the `numSamples` frames it is given, its output does not depend on how the audio is split into blocks, and it treats every channel alike: the EQ keeps separate filter state per channel (up to two), and the compressor and limiter are linked (one envelope follows the loudest channel and every channel gets the same gain). Their setters store atomics and may be called from any thread, the audio thread included (the master section's are, from `updateEngineParameters()`); a change applies at the start of the next block without a heap call (§8).

APVTS master parameters (`masterVolume`, EQ bands, compressor settings) are mirrored into `Mixer` via `PluginProcessor::updateEngineParameters()` using the `setMaster*()` setters (FLA-69). The mirror runs every block, so edits to those master controls made directly on the mixer (mixer-panel master strip) are overwritten by the parameter values; master saturation and limiter have no parameter and keep their mixer values.

Channel layout changes (`setNumChannels`) take `channelsLock` for writing and happen only while no block can run (§5, §9). Per-channel setters/getters and `getState`/`setState` take it for reading, so UI and state access are safe during a kit change; out-of-range channel indices are ignored (setters) or return defaults (getters). `setState` validates every value (non-finite → default, ranges clamped) and matches channels by index.

### MixerBus — deleted (FLA-73)

`MixerBus` (`Source/Core/MixerBus.h/.cpp`) was a 5-bus fixed routing layer predating `Mixer`. It was deleted in FLA-73. Master volume responsibility moved to `Mixer::setMasterVolume()`.

### FX chain (Mixer) ✅

| Stage | Class | File | Where |
|-------|-------|------|-------|
| 10-band EQ | `TenBandGraphicEQ` | `Source/DSP/TenBandGraphicEQ.h/.cpp` | channel strips, master |
| Saturation | `SaturationProcessor` | `Source/DSP/SaturationProcessor.h/.cpp` | channel strips, master |
| Compression | `CompressorProcessor` | `Source/DSP/CompressorProcessor.h/.cpp` | channel strips, master |
| Limiting | `LimiterProcessor` | `Source/DSP/LimiterProcessor.h/.cpp` | master |

### Panning

Equal-power panning formula in `Mixer`. Panning state exposed as `std::atomic<float>` per channel strip.

### Metering

`LevelMeter` and `PeakMeter` UI components hold `std::atomic<float>` written by the audio thread. A `juce::Timer` (20 ms tick) reads atomics on the message thread and repaints. This is the correct pattern — UI never touches audio buffers.

---

## 7. Kit Format

### flamkit.yaml ✅

The only kit definition format. Human-readable, version-controllable, community-editable. Every key, its default and its effect on playback are specified in [FeatureSpecs/FlamKitFormat.md](FeatureSpecs/FlamKitFormat.md).

```
MyKit/
├── flamkit.yaml
└── Samples/
    ├── Kick/
    │   ├── kick_v001_rr1.wav   ← multi-channel (1–16 channels per file)
    │   └── kick_v032_rr2.wav
    └── Snare/
```

### Data model (`Source/Formats/FlamKitLoader.h`)

```
DrumKit
├── formatVersion                       ← version the file declared (1 when absent)
├── name, author, version, description, coverImageFile, tags
├── channelNames: vector<String>        ← mic channel names for mixer strip labels
├── GlobalSettings { masterGain, maxPolyphony, useRoundRobin, defaultHumanization }
└── pieces: vector<DrumPiece>
    ├── name, midiNote
    ├── micChannels                     ← never parsed or written; always empty
    └── articulations: vector<Articulation>
        ├── name, chokeGroup, ADSR params
        └── layers: vector<SampleLayer>
            ├── sampleFile (juce::File)
            ├── velocityMin, velocityMax, gain, roundRobinGroup
            ├── preloadBuffer (shared_ptr<AudioBuffer<float>>) ← first 100ms
            └── totalSampleLength                              ← for streaming handoff
```

### Parsing (`Source/Formats/FlamKitLoader.cpp`)

| Operation | Notes |
|-----------|-------|
| `loadKit()` | Reads `.yaml` / `.yml` only; any other extension is an error. Checks `formatVersion` first and refuses newer versions. Resolves sample and cover paths (relative with `/` or `\`, or legacy absolute) to absolute `juce::File`s. Does not open the audio files. |
| `saveKit()` | Writes `formatVersion: FLAMKIT_FORMAT_VERSION` and every persisted field. Files inside the kit folder are written as relative `/` paths; files outside it as absolute paths, reported by `getNonPortablePaths()`. |

**yaml-cpp is always available:** CMake looks for it with `pkg-config` (`nix-shell` on NixOS, `yaml-cpp-dev` on Debian/Ubuntu) and otherwise fetches it with FetchContent, so `FLAM_YAML_SUPPORT=1` is set in every normal build. The `#ifdef` fallbacks in `FlamKitLoader.cpp` only report an error.

---

## 8. DSP Conventions

### Processor design pattern

Each mixer DSP processor follows this interface:

```cpp
void prepareToPlay(double sampleRate, ...);                    // not real-time safe; resets state
void process(juce::AudioBuffer<float>& buffer, int numSamples); // in place; no allocation
void reset();
```

`process()` touches exactly the first `numSamples` frames (never more than the buffer has) and gives the same output however the audio is split into blocks: tests render the same audio in blocks of 32, 64 and 512 frames, in irregular blocks and in one block, and require bit-identical output (`tests/dsp_test.cpp`). Multi-channel buffers are treated alike channel by channel: per-channel state (the EQ, up to `TenBandGraphicEQ::MAX_CHANNELS = 2`) or linked detection (compressor, limiter); never one channel's state carried into the next channel.

Parameters are `std::atomic<T>` members; setters may be called from any thread, the audio thread included, while `process()` runs. Pending changes are applied at the start of the next block. The EQ recomputes the coefficients of the bands whose gain changed (RBJ peaking filters computed in place, no `juce::dsp::IIR::Coefficients` objects, which are heap-allocated) and keeps the filter state, so a gain change takes effect at a block boundary. Its cascade runs in double, sample by sample, with denormals flushed (`juce::ScopedNoDenormals`).

### Composition over inheritance

DSP processors do not inherit from each other. `Mixer` composes `TenBandGraphicEQ`, `SaturationProcessor` and `CompressorProcessor` per channel strip, and those plus `LimiterProcessor` for the master section.

### JUCE DSP usage

The mixer's processors are plain C++ on `juce::AudioBuffer<float>`. Only `IRConvolver` (not yet used) uses `juce::dsp::` components: `Convolution`, `DelayLine`, `StateVariableTPTFilter`, prepared via `juce::dsp::ProcessSpec` in `prepareToPlay()`.

### Bypass pattern

```cpp
if (!enabled.load()) return;   // early return; no processing, no allocation
```

### Audio specifications (official kit standard)

| Property | Value | Rationale |
|----------|-------|-----------|
| Sample rate | 44.1 kHz or 48 kHz | Nyquist covers 20 kHz hearing limit; 96 kHz wastes disk/RAM with zero audible benefit |
| Bit depth | 24-bit minimum | Headroom for mixing headroom |
| Format | WAV (uncompressed) | Zero decode overhead; byte-level seeking for streaming; no FLAC decode spikes |
| Channels | 1–16 per file | Each WAV file = one hit, N mic channels |

---

## 9. Plugin & Bus Configuration

### BusesProperties (`Source/Plugin/PluginProcessor.cpp`)

Created by `FlamAudioProcessor::createBusLayout()` before base class initialization:
- 1 stereo output (`MainOutputChannels`)
- 16 mono output buses (`Bus1`–`Bus16`, enabled at construction; see below)

`CMakeLists.txt` declares `PLUGIN_OUTPUTS 2` for the JUCE plugin manifest. All 17 output buses are enabled statically at construction — see Static 17-bus layout below.

### Static 17-bus layout ✅

All 17 buses (1 stereo Main Mix + 16 mono individual channels) are declared **and enabled** at construction time in `createBusLayout()` (FLA-71). This is necessary because JUCE does not reliably support changing bus count after processor construction — hosts such as Logic (AU) and Cubase/Reaper (VST3) query bus layout during plugin load before any kit is selected, and enabling buses dynamically after that point caused observed crashes. Unused buses (kit has fewer than 16 channels) emit silence, which is safe and accepted by all tested hosts.

`configureBusesForChannelCount()` was deleted in FLA-71 as a dead code path.

### `processBlock()` (`Source/Plugin/PluginProcessor.cpp`) ✅

Audio thread, allocation-free for any block the host sends (`tests/PluginRenderTest.cpp` counts heap calls with `tests/AudioThreadAllocations.*`). Per host block:

1. **One render-mode verdict**: `KitLifecycle::blockRendersOffline(numSamples)` (below), called exactly once, since it also measures the host's block cadence. It is what the engine gets (`FlamEngine::setNonRealtime()`), and it alone decides whether the block may wait (step 4). A host flag left set after a bounce therefore never makes a real-time block wait for disk data.
2. **Clear the whole host buffer.** Channels no bus owns, and buses with no mixer channel, stay silent. Before `prepareToPlay()` (prepared size 0) the block ends here: silent, its notes dropped.
3. **Mirror the APVTS master parameters** into the mixer (`updateEngineParameters()`). An EQ band is set only when its gain changed; the EQ recomputes that band's coefficients on the next block, allocation-free.
4. **Offline only: wait for the kit** (`KitLifecycle::waitForOfflineRender()`, under **Offline rendering** below).
5. **Render in sub-blocks** of at most the prepared size. `prepareToPlay()` sizes everything to it (the engine's `internalBuffer`, the mixer's FX buffers, `mixerOutputBuffer` for the full bus layout, the engine's stereo scratch, and the sub-block MIDI buffer). Each sub-block:
   - gets its own MIDI slice, with offsets relative to it; events before the block go to the first, events past its end to the last;
   - runs `FlamEngine::processBlock()`, then `Mixer::process()`;
   - copies the Main Mix and each enabled bus into the host buffer at its offset.

   A block that fits is one sub-block with the host's MIDI as it is. A zero-length block plays its notes and renders nothing. The engine's output does not depend on block size, so one oversized host block renders exactly like the same audio in prepared-size blocks. A slice that would overflow the reserved MIDI buffer (64 KiB, thousands of notes) ends its sub-block at the first event that does not fit, and the next sub-block starts there.

Output channels come from the bus layout (`getChannelIndexInProcessBlockBuffer()`, enabled buses only), checked against the buffer, so a buffer with fewer channels than the layout gets only the channels it has.

### Parameters and automation (`AudioProcessorValueTreeState`)

`FlamAudioProcessor` registers these parameter groups via `createParameterLayout()`:

| Group | Parameters |
|-------|-----------|
| Engine | `humanization`, `masterVolume`, `polyphony`, `roundRobin` |
| Channel volumes | `closeVolume`, `overheadVolume`, `roomVolume`, `ambientVolume`, `bleedAmount` |
| Input | `inputGain` |
| 10-band EQ | `eqBypass`, `eq31Hz`…`eq16kHz` (10 float params) |
| Compressor | `compBypass`, `compAttack`, `compRelease`, `compHold`, `compThreshold`, `compRatio`, `compMakeupGain` |

All parameters are exposed for full DAW automation. They are persisted as part of the session state below.

### Session state (`getStateInformation()` / `setStateInformation()`) ✅

The host blob is XML (`copyXmlToBinary`), versioned:

```xml
<FlamKitSession version="2">
  <FLAM ...>                      <!-- APVTS parameters: exactly the v1 blob -->
  <Kit path="/abs/.../flamkit.yaml" name="Kit Name" dirName="kit-dir"
       kitId="…" depth="full" sampleRate="44100" sessionSampleRate="48000"/>  <!-- last four: installed variants only -->
  <MixerState ...>                <!-- Mixer::getState(): master + one <Channel index=… name=…> per strip -->
</FlamKitSession>
```

- **Version 1 (legacy)** is a bare `<FLAM>` APVTS tree. It restores the parameters; the kit comes from the default (below), as it did when the editor chose it. Unknown root tags and unreadable blobs are ignored.
- Version 2 children are looked up by type, so a later version that only adds nodes still restores. `<Kit>` is omitted while the session has no kit choice; a session without `<Kit>` still restores the master section of its `<MixerState>` (limiter and saturation have no parameters), and leaves the channel strips to whatever kit is loaded.
- The variant attributes (see **Sample-rate variants** below) are written only for a repository install, so every other kit saves byte-identically and the version stays 2: older builds ignore them, and v2 states without them still restore (the identity is read from the install path).

**Kit ownership.** `FlamAudioProcessor` owns the kit through `KitLifecycle` (`Source/Plugin/KitLifecycle.*`; reference/search helpers in `KitSession.*`). `loadKit(File)` and `setStateInformation()` are safe from the message thread and return immediately; one worker thread per processor parses the kit, calls `FlamEngine::loadKit()`, waits for the preload, then rebuilds the mixer for the kit's channels. Requests carry a generation number; the newest request wins, and a superseded load never touches the mixer. Each change is broadcast through the processor's `ChangeBroadcaster`; the editor is only a client (`getKitSnapshot()` for status, kit metadata and errors) and never loads kits or owns threads. The kit is parsed once by the worker for metadata; `FlamEngine::loadKit(File)` parses it a second time internally (its only entry point takes a path).

**Restore order.** Hosts call construct → `setStateInformation()` → `prepareToPlay()`, and may never open the editor. `setStateInformation()` applies the parameters at once and queues the kit restore; the `<MixerState>` is held as *pending* and applied only after the mixer has been rebuilt for the restored kit's channels. Channel settings follow their microphone by name (`matchChannelsToLayout()` in `KitSession.*`) when every saved and every new channel is named, the names are unique on each side and at least one is shared, so a kit whose mics were reordered or extended keeps each mic's settings (saved mics the kit no longer has are dropped); otherwise they match by position. The rebuild happens while the processor is suspended (`suspendProcessing()`), so `processBlock` never sees a half-built mixer; UI readers are guarded by `Mixer::channelsLock`. `getStateInformation()` during a restore writes the pending `<MixerState>` verbatim, so an early save loses nothing; during a user kit load, or a restore of a session saved without `<MixerState>`, it writes the master section without the old kit's strips.

**Finding the kit.** `<Kit>` holds the absolute path plus identity (kit `name` from the YAML, and `dirName`, the kit folder). If the path no longer exists, the search roots are tried: the folders containing the `kitPaths` library entries, and the repository install directory (`userApplicationDataDirectory/FlamKit/kits`). The kits below a root are listed by `kitindex::kitFilesBelow()`: `<root>/<dir>/flamkit.yaml` for a plain kit directory, and for a repository install, whose kit sits one level further down (`<root>/<id>[@<rate>-<depth>]/<archive folder>/flamkit.yaml`), the kit file its `flamkit-install.json` names (or the archive folder's, for a pre-variant install). A match is a kit whose directory is `dirName` and whose kit name matches, or else any listed kit with that kit name. When found, the session's reference is updated to the new path. An installed variant is found by its identity first (below).

**Missing kit.** If nothing matches, the status becomes `KitStatus::Missing`: the engine has no kit, the editor shows "Kit missing: <name>" in red with the path in the tooltip, the mixer is rebuilt to the saved layout with the saved settings, and the next save writes the same `<Kit>` and `<MixerState>` back. Another kit is never substituted.

**Default kit.** `lastLoadedKit` (written only when the user picks a kit in the editor) is a default for a brand-new instance and nothing else: it is used only when the instance has no kit request at all — no restored `<Kit>`, no user load — at `prepareToPlay()`, `createEditor()`, or after a legacy / kit-less restore. It must be in the library (`kitPaths`); otherwise the first library kit is used. A restored session always wins, including when a host prepares before restoring (the restore supersedes the default load). Each instance has its own session, so two instances hold different kits. The standalone app (`Source/Plugin/StandaloneApp.cpp`) takes the same path: `StandalonePluginHolder` stores this blob as `filterState` in its own settings file on close/quit and calls `setStateInformation()` from it at startup, before audio starts.

**Sample-rate variants.** A repository kit can be installed at several rates and depths (`kits/<id>@<rate>-<depth>/`, each with a `flamkit-install.json`; see `docs/kit-sample-rate-variants.md`). When the kit to load is such an install, the worker loads the installed sibling with the same kit id and depth at the session rate if there is one, else the copy asked for. Depth is never switched (lite and full are different kits to a mix), and a kit without install metadata loads exactly as asked.
- *Identity.* `<Kit>` stores `kitId` + `depth` (the identity), `sampleRate` (of the variant at `path`) and `sessionSampleRate` (the host rate when saved). If the saved variant is gone, a restore takes any installed rate of that identity, so a 48 kHz session opens with the installed 44.1 kHz copy (and the reverse) instead of reporting Missing. Re-saving keeps the same identity, so the session does not flip between rates. Only another depth installed is still Missing, with a note naming the installed depths.
- *When it is chosen.* Hosts usually call `setStateInformation()` before `prepareToPlay()`. Until the first `prepareToPlay()` the worker predicts the host rate with `sessionSampleRate`; the choice is made just before the engine load and checked again once the samples are in, so a normal session open loads one variant, once.
- *Rate changes.* `prepareToPlay()` passes its rate to `KitLifecycle::setHostSampleRate()`. When the loaded variant has a sibling at the new rate, a *Switch* request reloads the kit there on the worker: same reference while in flight (a save writes the committed variant and the live mixer), and the mixer strips are left as they are when the channels match (no suspend, no lock). A commit whose rate went stale starts the next switch under the same lock, so a waiter never sees the session idle on a stale variant. `FlamAudioProcessor::rescanKitVariants()` (called by the editor after a download of the session's kit) does the same for a newly installed rate.
- *Editor.* The kit label shows the variant rate ("Kit · 48 kHz"), with a tooltip when only another rate is installed; downloads use the session rate (`RepositoryManager::setPreferredSampleRate()`), and the Browse tab names the installed rates and offers "Get 48 kHz" when the session rate is missing.

**Offline rendering.** Before an offline block renders, `processBlock` waits for what it needs to play the session's kit (`KitLifecycle::waitForOfflineRender()`). One deadline covers all of it: up to 120 s by default (`KitLifecycle::offlineWaitTimeoutMs`; `setOfflineKitWaitTimeout()` for tests). This is the only kit wait: the processor turns the engine's own non-realtime wait off (`FlamEngine::setNonRealtimeKitWaitMs(0)`, §3), so a block past the plugin's deadline does not then wait inside the engine.
- *A kit request in flight.* The block waits for the worker's result and applies it inline. A bounce started straight after a session load therefore does not start with silence. The wait follows the whole chain, including a variant switch that a commit starts.
- *The engine's preloads.* A host that bounces at another rate calls `prepareToPlay(newRate)` and renders at once. Meanwhile the engine rebuilds every preload for the new rate on its kit-load thread and starts no note until all of them are published. `FlamEngine::isKitLoaded()` is false for exactly that time: `prepareToPlay()` sets it before returning, and the rebuild clears it only after the new rate is playable. After any kit request (a load replaces the rebuild), the block waits on `FlamEngine::waitForKitReady()` in 1 ms slices, so it wakes as soon as the engine publishes and still sees a kit request starting, the processor closing and its deadline; the bounce's first notes sound. The worker's wait for a load's preload (`waitForEnginePreload()`) is the same wait in 5 ms slices, ending when the request is superseded.

If the wait runs out, the block renders as things are. `KitSnapshot::warning` then says the render went ahead without the kit (the editor tints the kit label) until the next load or restore.

*Gaps.* Once the kit is there, an offline block waits for streamed sample data too, up to the engine's per-block disk deadline (`SampleStreamingManager::NON_REALTIME_TIMEOUT_MS`, 60 s). A stream that misses it plays silence from there, and the engine counts it (`FlamEngine::getStreamWaitTimeoutCount()`). `getKitSnapshot()` compares that count with its value when the warning was last cleared and, when it grew, adds "An offline render has gaps: N streamed samples did not arrive from disk in time and played as silence" to `warning`. The render thread does nothing beyond the engine's counter (no message is posted from it: that would lock the message queue), so the editor polls `FlamAudioProcessor::getKitWarningSerial()` (the same lock-free counter) at 4 Hz and refreshes when it changes. A stream whose file keeps failing to open (`NON_REALTIME_GIVE_UP_FAILURES`) is given up without counting a timeout, so that kind of gap is not reported. After a kit-request timeout the status stays Loading. After a rebuild timeout the warning names the rate. Later blocks do not wait again for the same request, or for the rebuild of the same `prepareToPlay()`. The bound is generous because a bounce has no deadline and is useless without its kit; it only ends a load that is stuck. In this mode the worker rebuilds the mixer while holding the callback lock instead of suspending, so no offline block is silenced; it only ever *tries* that lock, since an offline block may hold it while waiting for a request only the worker can produce. Real-time processing never waits: it plays whatever is ready and renders silence only for the few blocks the mixer rebuild is suspended (and drops notes while the engine rebuilds its preloads at a new rate). Whether the engine preloads whole samples for an offline render is configured on the engine separately.

*Which blocks count as offline* (`KitLifecycle::blockRendersOffline()`, once per host block; the same verdict holds for all of its sub-blocks and is what the engine is given): the host's `isNonRealtime()` flag, unless the blocks since the host last set it have arrived at real-time pace (1 s of audio taking at least 0.8 s of wall time). AU hosts set the flag through a property that can stay set after a bounce, and a real-time callback must not sit in a long wait. `FlamAudioProcessor::setNonRealtime()` forgets the measurement, so a freshly set flag is trusted. Limits: for the first second after the host sets the flag nothing is measured yet, so a stale flag can still make one block wait for a load started in that window; and an offline render at or below real-time speed is treated as real time for loads that start mid-render (no wait, and the rebuild suspends processing).

**`compLookahead` migration note (FLA-73):** The `comp_lookahead` APVTS parameter was removed because `SimpleCompressor::setLookahead()` was a no-op stub with no audible effect. `AudioProcessorValueTreeState` gracefully ignores unknown parameter keys when loading saved state, so pre-FLA-73 plugin presets load without crashing — the lookahead value is simply discarded.

---

## 10. Build System

### Requirements

| Component | Version |
|-----------|---------|
| CMake | 3.22+ |
| C++ standard | C++20 (`CMAKE_CXX_STANDARD 20`) |
| JUCE | 8.0.4 (via `FetchContent` from GitHub) |
| yaml-cpp | Optional (via `pkg-config`) |
| Xcode | Required for AU target (macOS) |
| MSVC / clang-cl | Required for VST3 on Windows |

### One-step build (hermetic)

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

JUCE is fetched automatically on first configure. No system JUCE install required.

### Build targets

| Target | Type | CMake name |
|--------|------|-----------|
| Plugin (VST3/AU/AAX/Standalone) | `juce_add_plugin` | `FLAM` |
| Headless renderer | `juce_add_console_app` | `flam-render` |
| Unit / integration tests | `add_subdirectory` | `Tests/` |

`FLAM_ENGINE_SOURCES` (defined in `CMakeLists.txt:154–166`) is a shared source list used by `FLAM`, `flam-render`, and test targets to avoid duplicate compilation.

### Platform-specific notes

| Platform | Notes |
|----------|-------|
| Linux | `JUCE_USE_PIPEWIRE=1`; requires X11 headers (`libx11-dev`, `libxrandr-dev`, `libxinerama-dev`, `libxext-dev`, `libxcursor-dev`) |
| macOS | Universal Binary (arm64 + x86_64) via `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"` |
| Windows | x64 only; ASIO SDK optional |

### Testing options

| CMake option | Default | Purpose |
|-------------|---------|---------|
| `FLAM_PLUGINVAL` | OFF | Downloads pluginval (GPLv3, Tracktion) and runs L3 host-contract tests; strictness 8; process-isolated (not linked) |
| `FLAM_SANITIZE` | OFF | Enables ASan+UBSan on L1/L2 test targets (Linux/macOS); use `scripts/run-sanitized-tests.sh` |

### CI matrix

GitHub Actions green-gates all three platform targets on every PR. See `.github/workflows/` for the matrix definition ([FLA-58](https://flam.paperclip.ing/FLA/issues/FLA-58) — 3-platform CI).

---

## 11. Coding Standards

### Language

C++20. Requires standard `concepts`, `ranges`, `std::span`, structured bindings, `if constexpr`, `[[nodiscard]]`.

### Memory management

- Prefer `std::unique_ptr` for sole-ownership heap objects
- `juce::OwnedArray<T>` for JUCE-managed component collections
- `std::shared_ptr<AudioBuffer<float>>` for sample data shared between `SampleLayer` and streaming system
- No raw `new`/`delete` in new code

### Style

- RAII for all resource management; no manual cleanup in destructors if a smart pointer handles it
- `const`-correctness: const member functions, const references for read-only parameters
- No comments explaining *what* the code does — name identifiers clearly instead
- Comments reserved for non-obvious *why*: RT-safety constraints, subtle invariants, host-compatibility workarounds
- `JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ClassName)` in every audio class

### License

GPLv3 (migrated from LGPL in [FLA-61](https://flam.paperclip.ing/FLA/issues/FLA-61)). Every source file must carry the SPDX header:

```cpp
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.
```

**Dependency license policy:** MIT, BSD, ISC, Apache-2.0, LGPL are acceptable. Proprietary or GPL-incompatible licenses are a hard merge block. JUCE 8 free tier is AGPL-3.0; for a local desktop plugin §13 network copyleft does not trigger, making GPLv3 for FlamKit compatible.

---

## 12. Known Architectural Debt

This section consolidates all 🟡 items. These are tracked, not hidden. Each item must be resolved before v1.0 ships.

### ~~Engine stereo → multi-channel integration gap~~ ✅ Resolved (FLA-72)

`VoiceManager::renderNextBlock()` writes to an N-channel `internalBuffer`. After FLA-70 the legacy stereo output was cleared; after FLA-72, `PluginProcessor::processBlock()` and `flam-render` both call `Mixer::process(engine.getMultiChannelBuffer(), ...)` to produce the final stereo output. The `Mixer` is the active signal path.

### ~~MixerBus orphan~~ ✅ Resolved (FLA-73)

`MixerBus.h/.cpp` was deleted. Master volume responsibility moved to `Mixer::setMasterVolume()` (wired via APVTS in FLA-69). No call sites remain.

### ~~SampleLoader orphan~~ ✅ Resolved (FLA-73)

`SampleLoader.h/.cpp` was deleted. It was never compiled into any target; its intended role is fully covered by `VoiceManager`'s inline preloading + `SampleStreamingManager`.

### ~~IRConvolver — no owner~~ ✅ Decision recorded (FLA-83)

**File:** `Source/DSP/IRConvolver.h/.cpp`

**Decision: Defer to v1.1.**

`IRConvolver` is a fully implemented convolution reverb using `juce::dsp::Convolution`. It is compiled (in `FLAM_ENGINE_SOURCES`) but intentionally not instantiated in `FlamEngine`, `PluginProcessor`, or `Mixer` for v1.0.

**Rationale:** Wiring convolution reverb into v1.0 requires bundling licensed IR files, implementing a file-chooser or IR browser UI, adding `flamkit.yaml` IR metadata support, and regenerating the L2 golden render. That scope conflicts with the v1.0 priority of shipping a polished, defect-free plugin. A plugin that works exceptionally well without reverb is preferable to one that ships reverb poorly.

**v1.1 integration plan (when scheduled):**
- Instantiate `IRConvolver` in `Mixer` master section, post-`LimiterProcessor`
- Add basic UI (wet/dry knob, IR file browser)
- Update `flamkit.yaml` spec to support per-kit IR file references
- Source CC0 or CC-BY licensed IR files for bundling
- Regenerate L2 golden render

### ~~SimpleCompressor lookahead stub~~ ✅ Resolved (FLA-73)

`comp_lookahead` APVTS parameter and `SimpleCompressor::setLookahead()` were removed. Saved states from before FLA-73 load without crashing — APVTS discards unknown parameter keys on state restore. See the migration note in §9.

### ~~Dynamic bus enablement — host negotiation~~ ✅ Resolved (FLA-71)

`configureBusesForChannelCount()` was deleted. The static 17-bus layout (1 stereo Main Mix + 16 mono buses, all enabled at construction) was adopted as the permanent strategy. Unused buses emit silence. See §9 for rationale.

### SimpleEQ and SimpleCompressor — orphaned headers

**Files:** `Source/DSP/SimpleEQ.h`, `Source/DSP/SimpleCompressor.h`

These header-only files were the FlamEngine-internal EQ and compressor before FLA-70/FLA-73 moved all post-render processing into `Mixer`. They are not listed in `FLAM_ENGINE_SOURCES` and are not `#include`d by any compiled file — invisible to the build system. They should be deleted once confirmed there is no plan to use them as lightweight single-strip processors elsewhere.

### JSON format — secondary path

**File:** `Source/Formats/FlamKitLoader.cpp:302`

`parseJsonKit()` exists and compiles. It is used by test fixtures. The YAML format is the primary and documented format. The JSON path should either be promoted to full parity or deprecated and removed to reduce maintenance surface.

---

*Last verified against `/Source` tree on 2026-06-11. Any class name added, removed, or renamed must be reflected here in the same PR.*
