#!/usr/bin/env python3
"""
An independent model of how FlamKit renders the golden-render fixture
(tests/GoldenRenderTest.cpp), to cross-check the committed reference
L1Tests/Fixtures/goldens/golden_render.f32 without a C++ build.

The reference itself is written by the C++ harness:
    FLAM_UPDATE_GOLDEN=1 ./flam-tests "[golden_render]"
This script never writes it. Run it to compare the model with the reference:
    python3 L1Tests/Fixtures/generate_golden.py            # prints the peak residual
    python3 L1Tests/Fixtures/generate_golden.py out.f32    # also writes the model's render

What it models, in float32 arithmetic where the engine uses float:
  - JUCE Random (48-bit LCG): seed=(seed*0x5DEECE66D+11)&0xFFFFFFFFFFFF
  - JUCE ADSR (linear attack/decay/sustain/release rates)
  - VoiceManager round-robin + history-filtering
  - SampleVoice at the fixture's rate (44.1 kHz files, 44.1 kHz host): frames are
    played as they are, no conversion. (At another rate the engine converts with a
    windowed-sinc converter, which this script does not model.)
  - FlamEngine.processBlock: renders up to each MIDI event, then applies it, so a
    note-on at offset k of a block sounds from exactly k.
  - Mixer at its defaults: each kit channel is a strip at unity gain, panned centre
    with the constant-power law, summed into the stereo main mix; no FX.
"""

import math
import os
import struct
import sys
import wave

# ── Parameters matching GoldenRenderTest.cpp ───────────────────────────────
SAMPLE_RATE   = 44100
BLOCK_SIZE    = 512
SEED          = 42
MIDI_NOTE     = 36
VELOCITY_BYTE = 102        # uint8 MIDI velocity (≈ 0.80315)
HIT_SAMPLES   = [0, 11025, 22050, 33075]   # every 250 ms
TOTAL_SAMPLES = 44100      # 1 second render

# ADSR from fixture flamkit.yaml (applied by SampleVoice.setEnvelopeParameters)
ATTACK_TIME   = 0.001   # 1 ms
DECAY_TIME    = 0.01    # 10 ms
SUSTAIN_LEVEL = 0.0
RELEASE_TIME  = 0.005   # 5 ms  (not used in practice: sample ends first)

# Layer gain from YAML
LAYER_GAIN = 1.0


def f32(x: float) -> float:
    """Rounds to the nearest float32, as the engine's float arithmetic does."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


# The engine's velocity (message.getVelocity() / 127.0f) and the Mixer's centre-pan gains.
VELOCITY_FLOAT = f32(VELOCITY_BYTE / 127.0)
PAN_ANGLE  = f32(f32(1.0 * f32(math.pi)) / 4.0)
PAN_LEFT   = f32(math.cos(PAN_ANGLE))
PAN_RIGHT  = f32(math.sin(PAN_ANGLE))

# ── JUCE Random (48-bit LCG) ────────────────────────────────────────────────
class JuceRandom:
    def __init__(self, seed: int):
        # Replicate: int64 seed stored in a 64-bit field, but the LCG mask
        # is 48-bit (& 0xFFFFFFFFFFFF).  Internally treated as unsigned.
        self.seed = int(seed) & 0xFFFF_FFFF_FFFF_FFFF

    def _next_int_raw(self) -> int:
        """juce::Random::nextInt() → returns unsigned 32-bit value."""
        self.seed = (self.seed * 0x5DEECE66D + 11) & 0xFFFF_FFFF_FFFF
        return (self.seed >> 16) & 0xFFFF_FFFF   # 32-bit unsigned

    def next_int(self, max_value: int) -> int:
        """juce::Random::nextInt(int maxValue).  Returns [0, max_value)."""
        if max_value <= 1:
            self._next_int_raw()   # always consume an RNG call
            return 0
        raw = self._next_int_raw()
        return int((raw * max_value) >> 32)


# ── JUCE ADSR (linear rates, state-machine) ──────────────────────────────
IDLE = 0; ATTACK = 1; DECAY = 2; SUSTAIN = 3; RELEASE = 4

def _adsr_rate(distance, time_s, sr):
    # juce::ADSR: (float) (distance / (timeInSeconds * sr)), the time a float
    return f32(distance / (f32(time_s) * sr)) if time_s > 0.0 else -1.0

ATTACK_RATE  = _adsr_rate(1.0,                  ATTACK_TIME,  SAMPLE_RATE)
DECAY_RATE   = _adsr_rate(f32(1.0 - SUSTAIN_LEVEL), DECAY_TIME, SAMPLE_RATE)

class ADSR:
    def __init__(self):
        self.env_val     = 0.0
        self.state       = IDLE
        self.release_rate = 0.0

    def note_on(self):
        if ATTACK_RATE > 0.0:
            self.state = ATTACK
        elif DECAY_RATE > 0.0:
            self.env_val = 1.0
            self.state = DECAY
        else:
            self.env_val = SUSTAIN_LEVEL
            self.state = SUSTAIN

    def get_next_sample(self) -> float:
        if self.state == IDLE:
            return 0.0
        elif self.state == ATTACK:
            self.env_val = f32(self.env_val + ATTACK_RATE)
            if self.env_val >= 1.0:
                self.env_val = 1.0
                self.state = DECAY if DECAY_RATE > 0.0 else SUSTAIN
        elif self.state == DECAY:
            self.env_val = f32(self.env_val - DECAY_RATE)
            if self.env_val <= SUSTAIN_LEVEL:
                self.env_val = SUSTAIN_LEVEL
                self.state = SUSTAIN
        elif self.state == SUSTAIN:
            self.env_val = SUSTAIN_LEVEL
        elif self.state == RELEASE:
            self.env_val = f32(self.env_val - self.release_rate)
            if self.env_val <= 0.0:
                self.env_val = 0.0
                self.state = IDLE
        return self.env_val

    def is_active(self) -> bool:
        return self.state != IDLE


# ── I/O helpers ─────────────────────────────────────────────────────────────
def read_wav_float(path):
    """Returns list of (left, right) float pairs."""
    with wave.open(path, 'r') as wf:
        n_ch   = wf.getnchannels()
        n_fr   = wf.getnframes()
        sw     = wf.getsampwidth()
        raw    = wf.readframes(n_fr)
    if sw == 2:
        count  = n_fr * n_ch
        ints   = struct.unpack(f"<{count}h", raw)
        scale  = 32768.0
    elif sw == 3:
        ints = []
        for i in range(0, len(raw), 3):
            v = int.from_bytes(raw[i:i+3], 'little', signed=True)
            ints.append(v)
        scale = 8388608.0
    else:
        raise ValueError(f"Unsupported sample width {sw}")
    floats = [v / scale for v in ints]
    if n_ch == 2:
        return list(zip(floats[0::2], floats[1::2]))
    else:
        return list(zip(floats, floats))


def read_f32(path):
    """The C++ harness's format: raw 32-bit floats, interleaved L/R, little-endian
    (juce::OutputStream::writeFloat)."""
    with open(path, 'rb') as f:
        raw = f.read()
    values = struct.unpack(f"<{len(raw) // 4}f", raw)
    return list(zip(values[0::2], values[1::2]))


def write_f32(path, samples_lr):
    with open(path, 'wb') as f:
        for l, r in samples_lr:
            f.write(struct.pack("<ff", l, r))
    print(f"  Wrote {len(samples_lr)} frames → {path}")


# ── Core rendering simulation ────────────────────────────────────────────────
def render():
    fixtures_root = os.path.dirname(os.path.abspath(__file__))
    samples_dir   = os.path.join(fixtures_root, "golden-kit", "samples")

    layer_data = [
        read_wav_float(os.path.join(samples_dir, "kick_a.wav")),  # idx 0
        read_wav_float(os.path.join(samples_dir, "kick_b.wav")),  # idx 1
    ]
    n_layers = len(layer_data)

    rng = JuceRandom(SEED)

    # Simulates RecentSampleHistory (MAX_HISTORY=10, historySize=min(3,n-1)=1)
    history_size = min(3, n_layers - 1)  # = 1
    recent = []   # circular list of recently played layer indices (newest last)

    # Output buffer
    out = [(0.0, 0.0)] * TOTAL_SAMPLES

    # All active voices: [adsr, layer_idx, playback_pos, first frame to render in this block]
    active_voices = []

    hit_idx = 0
    n_hits  = len(HIT_SAMPLES)

    for block_start in range(0, TOTAL_SAMPLES, BLOCK_SIZE):
        block_end = min(block_start + BLOCK_SIZE, TOTAL_SAMPLES)
        block_len = block_end - block_start

        # ── 1. Note-ons in this block: each voice starts at its event's offset ──
        while hit_idx < n_hits and HIT_SAMPLES[hit_idx] < block_end:
            # Filter layers by recent history
            avoid = set(recent[-history_size:]) if history_size > 0 else set()
            available = [i for i in range(n_layers) if i not in avoid]
            if not available:
                available = list(range(n_layers))

            # RNG pick (even if len==1, one RNG call is consumed)
            chosen = available[rng.next_int(len(available))]
            recent.append(chosen)
            if len(recent) > 10:  # MAX_HISTORY
                recent.pop(0)

            adsr = ADSR()
            adsr.note_on()
            active_voices.append([adsr, chosen, 0, HIT_SAMPLES[hit_idx] - block_start])
            hit_idx += 1

        # ── 2. Render all active voices into block ─────────────────────────────
        block_buf = [0.0] * (block_len * 2)  # interleaved L/R

        for voice in active_voices:
            adsr, layer_idx, pos, first = voice
            data = layer_data[layer_idx]
            total_len = len(data)

            for s in range(first, block_len):
                if pos >= total_len:
                    adsr.env_val = 0.0
                    adsr.state = IDLE
                    break

                env = adsr.get_next_sample()
                if not adsr.is_active():
                    break

                final_gain = f32(f32(LAYER_GAIN * VELOCITY_FLOAT) * env)
                l, r = data[pos]
                block_buf[s * 2]     = f32(block_buf[s * 2] + f32(l * final_gain))
                block_buf[s * 2 + 1] = f32(block_buf[s * 2 + 1] + f32(r * final_gain))
                pos += 1   # same rate: one source frame per output frame

            voice[2] = pos  # update position
            voice[3] = 0    # later blocks render from their start

        # ── 3. Mixer: both channels, panned centre, into the main mix ─────────
        for s in range(block_len):
            left, right = block_buf[s * 2], block_buf[s * 2 + 1]
            out[block_start + s] = (
                f32(f32(left * PAN_LEFT) + f32(right * PAN_LEFT)),
                f32(f32(left * PAN_RIGHT) + f32(right * PAN_RIGHT)),
            )

        # ── 4. Remove finished voices ──────────────────────────────────────────
        active_voices = [v for v in active_voices if v[0].is_active()]

    return out


if __name__ == "__main__":
    print("Modelling the FlamKit golden render...")
    output = render()
    if len(sys.argv) > 1:
        write_f32(sys.argv[1], output)

    nonzero = sum(1 for l, r in output if abs(l) > 1e-9 or abs(r) > 1e-9)
    print(f"  Non-zero frames: {nonzero} / {TOTAL_SAMPLES}")

    golden_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "goldens", "golden_render.f32")
    golden = read_f32(golden_path)
    if len(golden) != len(output):
        sys.exit(f"  {golden_path}: {len(golden)} frames, the model has {len(output)}")
    peak = max(max(abs(a[0] - b[0]), abs(a[1] - b[1])) for a, b in zip(output, golden))
    db = 20.0 * math.log10(peak) if peak > 0.0 else float("-inf")
    print(f"  Peak residual against {os.path.basename(golden_path)}: {peak:.3g} ({db:.1f} dBFS)")
    sys.exit(0 if db < -120.0 else 1)   # GoldenRenderTest's threshold
