// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../Core/FlamEngine.h"
#include "../Core/Mixer.h"
#include "KitSession.h"
#include <array>
#include <atomic>

namespace flam {

/**
 * FLAM's plugin processor. It owns the kit lifecycle: loading a kit, configuring the mixer for
 * the kit's channels, and saving/restoring both with the session. The editor is only a client
 * (see loadKit() / getKitSnapshot() and the ChangeBroadcaster notifications).
 *
 * Threading:
 *   - loadKit(), getKitSnapshot(), waitForKitLoad(), get/setStateInformation(): any non-audio
 *     thread. They return without waiting for kit I/O.
 *   - Kit parsing, engine loading and mixer reconfiguration run on one processor-owned worker
 *     thread, joined in the destructor. Later requests supersede earlier ones.
 *   - Listeners are told (asynchronously, on the message thread) when a request starts and
 *     when it finishes or fails.
 */
class FlamAudioProcessor : public juce::AudioProcessor,
                           public juce::ChangeBroadcaster
{
public:
    /** Root tag of the session state written by getStateInformation(). Version 1 is the
        legacy format: a bare APVTS tree tagged "FLAM", still accepted on restore. */
    static const juce::Identifier stateType;  // "FlamKitSession"
    static constexpr int stateVersion = 2;

    FlamAudioProcessor();
    ~FlamAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

    /** The host's render mode. A non-realtime block may wait for a kit still loading (or for
        the engine's samples at a new rate), and the engine then waits for disk data; both are
        skipped when the blocks arrive at real-time pace despite the flag (a host that left it
        set after a bounce), so a real-time callback does not stall. */
    void setNonRealtime(bool shouldBeNonRealtime) noexcept override;

#ifndef JucePlugin_PreferredChannelConfigurations
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
#endif

    /** Any block size, including 0 and blocks larger than prepareToPlay()'s, and any channel
        count: a buffer with fewer channels than the layout gets the channels it has, extra
        channels are silent. Before prepareToPlay() the block is silent. Allocation-free. */
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override;

    const juce::String getName() const override;

    bool acceptsMidi() const override;
    bool producesMidi() const override;
    bool isMidiEffect() const override;
    double getTailLengthSeconds() const override;

    int getNumPrograms() override;
    int getCurrentProgram() override;
    void setCurrentProgram(int index) override;
    const juce::String getProgramName(int index) override;
    void changeProgramName(int index, const juce::String& newName) override;

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    FlamEngine* getEngine() { return &engine; }

    juce::AudioProcessorValueTreeState& getValueTreeState() { return parameters; }

    Mixer* getMixer() { return perChannelMixer.get(); }

    // ========================================================================
    // Kit lifecycle

    /** Asynchronously load a kit chosen by the user. The mixer is reset for the kit's channels.
        Supersedes any load or restore still in flight. Any non-audio thread. */
    void loadKit(const juce::File& kitFile);

    /** Current kit status, reference and metadata. Any non-audio thread. */
    KitSnapshot getKitSnapshot() const;

    /** Changes when the snapshot's warning may have changed without a change message: an offline
        render whose streamed samples did not arrive from disk in time (the render thread only
        counts them; posting a message from it would lock the message queue). Lock-free, any
        thread; the editor polls it. */
    uint64_t getKitWarningSerial() const noexcept { return engine.getStreamWaitTimeoutCount(); }

    /** Block until no kit request is in flight (the mixer is configured and any restored
        mixer state applied). Returns false on timeout. Not for the audio thread. */
    bool waitForKitLoad(int timeoutMs) const;

    /** Replace where the default kit and moved kits are looked up. Call before the first
        prepareToPlay / setStateInformation / createEditor (tests use this to stay out of the
        user's settings). */
    void setKitLocations(KitLocations locations);

    /** The installed variants of a kit changed (e.g. a download finished). If the session kit
        is an installed variant not at the host rate, switches to a sibling now installed at
        that rate; the mixer is untouched. Any non-audio thread; returns without waiting. */
    void rescanKitVariants();

    /** How long an offline (non-realtime) block waits for a kit still loading before it renders
        without it and the snapshot carries a warning. Default 120 s; tests shorten it. */
    void setOfflineKitWaitTimeout(int milliseconds);

    /** Implementation of the kit lifecycle (KitLifecycle.h); not part of the editor's API. */
    class KitLifecycle;

private:
    // Helper to create bus properties (called before base class initialization)
    static juce::AudioProcessor::BusesProperties createBusLayout();

    FlamEngine engine;
    std::unique_ptr<Mixer> perChannelMixer;
    juce::AudioProcessorValueTreeState parameters;

    juce::AudioParameterFloat* humanizationParam{nullptr};
    juce::AudioParameterFloat* masterVolumeParam{nullptr};
    juce::AudioParameterFloat* closeVolumeParam{nullptr};
    juce::AudioParameterFloat* overheadVolumeParam{nullptr};
    juce::AudioParameterFloat* roomVolumeParam{nullptr};
    juce::AudioParameterFloat* ambientVolumeParam{nullptr};
    juce::AudioParameterFloat* bleedAmountParam{nullptr};
    juce::AudioParameterInt* polyphonyParam{nullptr};
    juce::AudioParameterBool* roundRobinParam{nullptr};

    // Mixer section parameters
    juce::AudioParameterFloat* inputGainParam{nullptr};

    // 10-band EQ parameters (standard frequencies)
    juce::AudioParameterBool* eqBypassParam{nullptr};  // Note: named bypass but stores "enabled" state
    juce::AudioParameterFloat* eq31HzParam{nullptr};
    juce::AudioParameterFloat* eq62HzParam{nullptr};
    juce::AudioParameterFloat* eq125HzParam{nullptr};
    juce::AudioParameterFloat* eq250HzParam{nullptr};
    juce::AudioParameterFloat* eq500HzParam{nullptr};
    juce::AudioParameterFloat* eq1kHzParam{nullptr};
    juce::AudioParameterFloat* eq2kHzParam{nullptr};
    juce::AudioParameterFloat* eq4kHzParam{nullptr};
    juce::AudioParameterFloat* eq8kHzParam{nullptr};
    juce::AudioParameterFloat* eq16kHzParam{nullptr};

    // Compressor parameters
    juce::AudioParameterBool* compBypassParam{nullptr};  // Note: named bypass but stores "enabled" state
    juce::AudioParameterFloat* compAttackParam{nullptr};
    juce::AudioParameterFloat* compReleaseParam{nullptr};
    juce::AudioParameterFloat* compHoldParam{nullptr};
    juce::AudioParameterFloat* compThresholdParam{nullptr};
    juce::AudioParameterFloat* compRatioParam{nullptr};
    juce::AudioParameterFloat* compMakeupGainParam{nullptr};

    juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();
    void updateEngineParameters();

    // processBlock() renders a host block in sub-blocks of at most preparedBlockSize frames,
    // the size the engine and mixer were prepared for. Where each sub-block's audio goes in the
    // host buffer (-1: not in the buffer), read once per host block.
    struct OutputChannels
    {
        int mainLeft = -1;
        int mainRight = -1;
        std::array<int, Mixer::maxChannels> bus{};  // index 0 = Bus 1
        int numBuses = 0;                           // mixer channels with a bus slot
    };
    OutputChannels findOutputChannels(const juce::AudioBuffer<float>& buffer) const;
    void renderSubBlock(juce::AudioBuffer<float>& buffer, const OutputChannels& outputs,
                        int startSample, int numSamples, juce::MidiBuffer& midi);

    // MIDI bytes reserved for one sub-block's events (thousands of notes). A sub-block whose
    // events would not fit ends at the first one that does not; the next starts there. Splitting
    // at an event changes nothing (the engine's output is independent of block size), and
    // nothing is allocated.
    static constexpr int subBlockMidiBytes = 64 * 1024;

    // 0 until prepareToPlay(): until then processBlock() renders silence.
    std::atomic<int> preparedBlockSize{0};

    // Sized in prepareToPlay() (real-time safe):
    juce::AudioBuffer<float> mixerOutputBuffer;  // Main Mix (2) + one channel per possible bus
    juce::AudioBuffer<float> engineScratch;      // the engine's legacy stereo output (unused)
    juce::MidiBuffer subBlockMidi;               // one sub-block's events, offsets shifted

    // Kit loading worker + session kit state. Stopped (joined) first in the destructor, so it
    // never outlives the engine or mixer it drives.
    std::unique_ptr<KitLifecycle> kitLifecycle;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FlamAudioProcessor)
};

} // namespace flam
