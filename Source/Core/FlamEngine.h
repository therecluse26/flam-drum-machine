// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>
#include <atomic>

namespace flam {

class VoiceManager;
class FlamKitLoader;

class FlamEngine : public juce::AudioProcessorGraph
{
public:
    FlamEngine();
    ~FlamEngine();

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

    /** Renders the block in segments split at MIDI events, so every event takes effect
     *  at its exact sample offset and output doesn't depend on the host block size. */
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;

    /** Non-realtime rendering (offline bounce): processBlock waits for a kit load or
     *  rebuild in progress, then for streamed sample data, instead of dropping notes or
     *  playing silence, so the output is complete and deterministic. The waits hold none
     *  of the engine's locks and are bounded (see getKitWaitTimeoutCount and
     *  getStreamWaitTimeoutCount). Cheap to call every block. */
    void setNonRealtime(bool isNonRealtime) noexcept override;

    void loadKit(const juce::File& kitFile);
    void clearKit();

    void setHumanizationAmount(float amount);
    float getHumanizationAmount() const { return humanization.load(); }

    void setLatencyCompensation(int samples);
    int getLatencyCompensation() const { return latencyCompensation.load(); }

    // Direct note triggering (for UI pads, etc.). Thread-safe against processBlock.
    // sampleOffset delays the hit by that many frames into the next rendered block.
    // Never waits long: while a non-realtime render is waiting for the disk, or if the
    // voices stay busy for 50 ms, the hit is dropped (see getDroppedControlCount).
    void triggerNote(int midiNote, float velocity, int sampleOffset = 0);
    // Explicit ADSR release. MIDI note-off doesn't call this: drum hits are one-shot and
    // stop only for a choke, a same-note retrigger or a voice steal. Gives up like
    // triggerNote.
    void releaseNote(int midiNote, int sampleOffset = 0);
    /** triggerNote/releaseNote calls dropped because a render held the voices. */
    uint64_t getDroppedControlCount() const noexcept;

    /** Seed both RNGs (humanization + round-robin) for deterministic/test mode.
     *  Not real-time safe — call only from the non-audio thread before playback starts. */
    void seedRNG(uint64_t seed) noexcept;

    /** Offline mode: loads whole samples (up to 30 s) instead of the 100 ms preload, and
     *  renders non-realtime. Call before loadKit(). */
    void setOfflineMode(bool offline);

    /** Times a voice needed streamed frames that had not arrived (played as silence).
     *  Stays 0 in non-realtime and offline rendering. */
    uint64_t getStreamUnderrunCount() const noexcept;

    /** Non-realtime disk waits that gave up at their block's deadline (60 s; data played
     *  as silence). 0 unless the storage stopped answering. */
    uint64_t getStreamWaitTimeoutCount() const noexcept;

    /** False from the moment a loadKit, clearKit or rate-changing prepareToPlay starts
     *  until the kit it asked for is published (or cancelled by a later one); never true
     *  in between. */
    bool isKitLoaded() const;

    /** Blocks until isKitLoaded(). CLI/test use only. */
    void waitForKitLoaded() const;
    /** Waits up to timeoutMs (< 0: forever) for isKitLoaded(); false on timeout. */
    bool waitForKitReady(int timeoutMs) const;
    /** Grows by one each time the engine becomes ready (the last pending kit request
     *  ends). Read it before a request and wait for it to grow: unlike polling
     *  isKitLoaded(), that can't miss a load that started and finished in between. */
    uint64_t getKitReadyGeneration() const noexcept;
    /** How long a non-realtime processBlock waits for a kit load or rebuild in progress
     *  before rendering. Default 120000 (two minutes). 0 (or less) disables the wait, for
     *  a caller that waits itself (the plugin). It gives up at most once per set of
     *  pending requests (later blocks render at once until another load, clear or
     *  rebuild starts), and real-time blocks never wait. Any thread. */
    void setNonRealtimeKitWaitMs(int milliseconds) noexcept;
    int getNonRealtimeKitWaitMs() const noexcept;
    /** Times a non-realtime block gave up waiting for a kit load or rebuild and rendered
     *  without it: notes in it and after it may be missing until the kit is ready. */
    uint64_t getKitWaitTimeoutCount() const noexcept;

    VoiceManager* getVoiceManager() const { return voiceManager.get(); }

    // Level metering
    float getInputLevel() const { return inputLevel.load(std::memory_order_relaxed); }
    float getOutputLevel() const { return outputLevel.load(std::memory_order_relaxed); }

    // Multi-channel support
    int getRequiredChannelCount() const;

    /**
     * Get the internal multi-channel rendering buffer.
     * This contains the full multi-channel output from voice rendering,
     * before any downmixing or processing. Used by Mixer.
     */
    const juce::AudioBuffer<float>& getMultiChannelBuffer() const { return internalBuffer; }

private:
    std::unique_ptr<VoiceManager> voiceManager;
    std::unique_ptr<FlamKitLoader> kitLoader;

    std::atomic<float> humanization{0.0f};
    std::atomic<int> latencyCompensation{0};

    // Level metering (updated from audio thread, read from UI thread)
    std::atomic<float> inputLevel{0.0f};
    std::atomic<float> outputLevel{0.0f};

    double currentSampleRate{44100.0};
    int currentBlockSize{512};

    // Multi-channel internal rendering buffer
    juce::AudioBuffer<float> internalBuffer;

    juce::Random randomGenerator;
    juce::SpinLock randomLock;   // humanization runs on the audio and message threads

    void handleMidiEvent(const juce::MidiMessage& message);
    float applyHumanization(float velocity);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FlamEngine)
};

} // namespace flam