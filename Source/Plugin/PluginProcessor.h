// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "../Core/FlamEngine.h"
#include "../Core/Mixer.h"
#include "KitSession.h"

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

    /** The host's render mode. A non-realtime block may wait for a kit still loading; that
        wait is skipped when the blocks arrive at real-time pace despite the flag (a host that
        left it set after a bounce), so a real-time callback does not stall. */
    void setNonRealtime(bool shouldBeNonRealtime) noexcept override;

#ifndef JucePlugin_PreferredChannelConfigurations
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
#endif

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

    // Pre-allocated buffer for mixer stereo output (real-time safe)
    juce::AudioBuffer<float> mixerOutputBuffer;

    // Kit loading worker + session kit state. Stopped (joined) first in the destructor, so it
    // never outlives the engine or mixer it drives.
    std::unique_ptr<KitLifecycle> kitLifecycle;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FlamAudioProcessor)
};

} // namespace flam
