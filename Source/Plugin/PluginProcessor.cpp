// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "KitLifecycle.h"
#include "../Core/VoiceManager.h"

namespace flam {

const juce::Identifier FlamAudioProcessor::stateType { "FlamKitSession" };

juce::AudioProcessor::BusesProperties FlamAudioProcessor::createBusLayout()
{
    // Static 17-bus layout: 1 stereo Main Mix + 16 mono individual channels.
    //
    // All buses are declared and ENABLED here at construction time because JUCE does not
    // reliably support changing bus *count* after the processor is constructed. Hosts such as
    // Logic (AU) and Cubase/Reaper (VST3) query the bus layout during plugin load — before any
    // kit is selected — and use it to build their internal routing graph. Calling bus->enable()
    // or bus->enable(false) after that window is host-undefined behaviour and was the source of
    // observed crashes. Unused buses (kit has fewer than 16 channels) simply emit silence, which
    // is safe and accepted by all tested hosts.
    return juce::AudioProcessor::BusesProperties()
        .withOutput("Main Mix", juce::AudioChannelSet::stereo(), true)
        .withOutput("Bus 1", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 2", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 3", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 4", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 5", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 6", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 7", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 8", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 9", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 10", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 11", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 12", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 13", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 14", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 15", juce::AudioChannelSet::mono(), true)
        .withOutput("Bus 16", juce::AudioChannelSet::mono(), true);
}

FlamAudioProcessor::FlamAudioProcessor()
    : AudioProcessor(createBusLayout())
    , perChannelMixer(std::make_unique<Mixer>())
    , parameters(*this, nullptr, juce::Identifier("FLAM"), createParameterLayout())
{
    // Initialize mixer with 2 default channels
    std::vector<juce::String> defaultChannels = {"Channel 1", "Channel 2"};
    perChannelMixer->setNumChannels(2, defaultChannels);
    humanizationParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("humanization"));
    masterVolumeParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("master_volume"));
    closeVolumeParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("close_volume"));
    overheadVolumeParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("overhead_volume"));
    roomVolumeParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("room_volume"));
    ambientVolumeParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("ambient_volume"));
    bleedAmountParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("bleed_amount"));
    polyphonyParam = dynamic_cast<juce::AudioParameterInt*>(
        parameters.getParameter("polyphony"));
    roundRobinParam = dynamic_cast<juce::AudioParameterBool*>(
        parameters.getParameter("round_robin"));

    // Mixer parameters
    inputGainParam = dynamic_cast<juce::AudioParameterFloat*>(
        parameters.getParameter("input_gain"));

    // EQ parameters
    eqBypassParam = dynamic_cast<juce::AudioParameterBool*>(parameters.getParameter("eq_enabled"));
    eq31HzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_31hz"));
    eq62HzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_62hz"));
    eq125HzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_125hz"));
    eq250HzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_250hz"));
    eq500HzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_500hz"));
    eq1kHzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_1khz"));
    eq2kHzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_2khz"));
    eq4kHzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_4khz"));
    eq8kHzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_8khz"));
    eq16kHzParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("eq_16khz"));

    // Compressor parameters
    compBypassParam = dynamic_cast<juce::AudioParameterBool*>(parameters.getParameter("comp_enabled"));
    compAttackParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_attack"));
    compReleaseParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_release"));
    compHoldParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_hold"));
    compThresholdParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_threshold"));
    compRatioParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_ratio"));
    compMakeupGainParam = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("comp_makeup_gain"));

    // An offline block waits for a kit load or rebuild in KitLifecycle::waitForOfflineRender(),
    // which owns the deadline, the warning and giving up once. The engine's own wait would
    // start again after the plugin gave up, so it is off.
    engine.setNonRealtimeKitWaitMs(0);

    // Last: its worker drives the engine and mixer above. No kit is loaded here — the host
    // restores state next, and only an instance without restored state gets the default kit
    // (see prepareToPlay / createEditor).
    kitLifecycle = std::make_unique<KitLifecycle>(*this);
}

FlamAudioProcessor::~FlamAudioProcessor()
{
    // Join the kit worker before the engine and mixer it uses are destroyed.
    kitLifecycle->stop();
    removeAllChangeListeners();
}

const juce::String FlamAudioProcessor::getName() const
{
    return JucePlugin_Name;
}

bool FlamAudioProcessor::acceptsMidi() const
{
#if JucePlugin_WantsMidiInput
    return true;
#else
    return false;
#endif
}

bool FlamAudioProcessor::producesMidi() const
{
#if JucePlugin_ProducesMidiOutput
    return true;
#else
    return false;
#endif
}

bool FlamAudioProcessor::isMidiEffect() const
{
#if JucePlugin_IsMidiEffect
    return true;
#else
    return false;
#endif
}

double FlamAudioProcessor::getTailLengthSeconds() const
{
    return 0.0;
}

int FlamAudioProcessor::getNumPrograms()
{
    return 1;
}

int FlamAudioProcessor::getCurrentProgram()
{
    return 0;
}

void FlamAudioProcessor::setCurrentProgram(int index)
{
    juce::ignoreUnused(index);
}

const juce::String FlamAudioProcessor::getProgramName(int index)
{
    juce::ignoreUnused(index);
    return {};
}

void FlamAudioProcessor::changeProgramName(int index, const juce::String& newName)
{
    juce::ignoreUnused(index, newName);
}

void FlamAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    // processBlock() splits host blocks into sub-blocks of this size, so a host that reports
    // no usable size still gets a working one.
    const int blockSize = juce::jmax(1, samplesPerBlock);

    // At a new rate the engine starts rebuilding its preloads in the background here; an
    // offline block waits for that (KitLifecycle::waitForOfflineRender()).
    engine.prepareToPlay(sampleRate, blockSize);

    // Re-prepare the mixer's DSP only. Its channel layout belongs to the kit and is set by the
    // kit lifecycle; rebuilding it here would wipe the restored mixer settings.
    kitLifecycle->prepareMixer(sampleRate, blockSize);

    // An installed kit variant follows the session rate: a new rate with a matching sibling
    // installed switches to it in the background (same kit and depth, mixer untouched).
    kitLifecycle->setHostSampleRate(sampleRate);

    // Everything a sub-block renders into, for the full bus layout: Main Mix (stereo) plus one
    // mono bus per possible mixer channel. Neither a kit change nor a host block of any size
    // then needs an allocation on the audio thread.
    mixerOutputBuffer.setSize(2 + Mixer::maxChannels, blockSize, false, false, true);
    engineScratch.setSize(2, blockSize, false, false, true);
    subBlockMidi.ensureSize(static_cast<size_t>(subBlockMidiBytes));
    preparedBlockSize.store(blockSize, std::memory_order_release);

    updateEngineParameters();

    // A brand-new instance (no restored state, no user choice) gets the default kit.
    kitLifecycle->requestDefaultIfIdle();
}

void FlamAudioProcessor::setNonRealtime(bool shouldBeNonRealtime) noexcept
{
    // Forget the measured block cadence first, so a fresh flag is trusted until the blocks show
    // otherwise (a block running between the two lines still sees the old flag).
    if (kitLifecycle != nullptr)
        kitLifecycle->forgetRenderCadence();
    AudioProcessor::setNonRealtime(shouldBeNonRealtime);
}

void FlamAudioProcessor::releaseResources()
{
    engine.releaseResources();
}

#ifndef JucePlugin_PreferredChannelConfigurations
bool FlamAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    // Main Mix must be stereo
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
        return false;

    // Individual buses (if enabled) must be mono
    for (int busIdx = 1; busIdx < layouts.outputBuses.size(); ++busIdx)
    {
        if (!layouts.getChannelSet(false, busIdx).isDisabled() &&
            layouts.getChannelSet(false, busIdx) != juce::AudioChannelSet::mono())
            return false;
    }

    return true;
}
#endif


void FlamAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    juce::ScopedNoDenormals noDenormals;
    const int numSamples = buffer.getNumSamples();

    // One verdict per host block (it also measures the host's block cadence): does this block
    // render offline? Only then does the engine wait for streamed data, and only then may the
    // block wait for the kit. A non-realtime flag whose blocks arrive at real-time pace counts
    // as real time (see blockRendersOffline()), so a stale flag never stalls the audio thread.
    const bool offline = kitLifecycle->blockRendersOffline(numSamples);
    engine.setNonRealtime(offline);

    // Every channel starts silent: channels no bus owns, and buses without a mixer channel,
    // stay that way.
    buffer.clear();

    // Before prepareToPlay() nothing is sized for rendering: the block stays silent and its
    // notes are dropped. Each size is checked, so no sub-block can outgrow a buffer.
    const int subBlockSize = juce::jmin(preparedBlockSize.load(std::memory_order_acquire),
                                        engine.getMultiChannelBuffer().getNumSamples(),
                                        mixerOutputBuffer.getNumSamples(),
                                        engineScratch.getNumSamples());
    if (subBlockSize <= 0 || perChannelMixer == nullptr)
    {
        midiMessages.clear();
        return;
    }

    updateEngineParameters();

    // Offline render straight after a restore, or straight after prepareToPlay() at a new rate:
    // wait for the kit and the engine's preloads instead of rendering without them. Real-time
    // processing never waits; it plays whatever is ready.
    if (offline)
        kitLifecycle->waitForOfflineRender();

    const auto outputs = findOutputChannels(buffer);

    // The usual case: the block fits, and takes the host's MIDI as it is.
    if (numSamples <= subBlockSize)
    {
        renderSubBlock(buffer, outputs, 0, numSamples, midiMessages);
        midiMessages.clear();
        return;
    }

    // A block larger than the prepared size: sub-blocks of at most subBlockSize frames, each
    // with its own events, offsets relative to the sub-block. Events before the block go to the
    // first sub-block, events past its end to the last (the engine plays them on its first or
    // last frame, as it would in one block).
    auto event = midiMessages.cbegin();
    const auto noMoreEvents = midiMessages.cend();
    constexpr int eventHeaderBytes = static_cast<int>(sizeof(juce::int32) + sizeof(juce::uint16));

    for (int start = 0; start < numSamples || event != noMoreEvents;)
    {
        int end = juce::jmin(start + subBlockSize, numSamples);
        const bool lastSubBlock = end == numSamples;

        subBlockMidi.clear();
        for (; event != noMoreEvents; ++event)
        {
            const auto meta = *event;
            if (!lastSubBlock && meta.samplePosition >= end)
                break;

            if (subBlockMidi.data.size() + eventHeaderBytes + meta.numBytes > subBlockMidiBytes)
            {
                if (subBlockMidi.isEmpty())
                    continue;  // larger than the whole reserve (a huge SysEx): the engine ignores it anyway

                // Full: end this sub-block at the event; the next one starts with it. A
                // zero-length sub-block (the event is on `start`) just plays its events.
                end = juce::jlimit(start, juce::jmax(start, numSamples - 1), meta.samplePosition);
                break;
            }

            subBlockMidi.addEvent(meta.data, meta.numBytes, juce::jmax(0, meta.samplePosition - start));
        }

        renderSubBlock(buffer, outputs, start, end - start, subBlockMidi);
        start = end;
    }

    midiMessages.clear();
}

FlamAudioProcessor::OutputChannels FlamAudioProcessor::findOutputChannels(
    const juce::AudioBuffer<float>& buffer) const
{
    // The layout says where each bus is; the buffer may still have fewer channels than that.
    const int available = buffer.getNumChannels();
    auto channelOf = [this, available](int busIndex, int channel) {
        const auto* bus = getBus(false, busIndex);
        if (bus == nullptr || !bus->isEnabled() || channel >= bus->getNumberOfChannels())
            return -1;
        const int index = getChannelIndexInProcessBlockBuffer(false, busIndex, channel);
        return index < available ? index : -1;
    };

    OutputChannels outputs;
    const int numBuses = getBusCount(false);
    if (numBuses > 0)
    {
        outputs.mainLeft = channelOf(0, 0);
        outputs.mainRight = channelOf(0, 1);
    }

    outputs.numBuses = juce::jlimit(0, juce::jmax(0, juce::jmin(Mixer::maxChannels, numBuses - 1)),
                                    perChannelMixer->getNumChannels());
    for (int i = 0; i < outputs.numBuses; ++i)
        outputs.bus[static_cast<size_t>(i)] = channelOf(1 + i, 0);
    return outputs;
}

void FlamAudioProcessor::renderSubBlock(juce::AudioBuffer<float>& buffer, const OutputChannels& outputs,
                                        int startSample, int numSamples, juce::MidiBuffer& midi)
{
    // The engine renders into its own multi-channel buffer and clears the stereo buffer it is
    // given (and the MIDI); a view of the scratch buffer gives it this sub-block's length. The
    // view refers to existing channels, so it allocates nothing.
    juce::AudioBuffer<float> engineOut(engineScratch.getArrayOfWritePointers(),
                                       engineScratch.getNumChannels(), numSamples);
    engine.processBlock(engineOut, midi);

    if (numSamples == 0)
        return;  // a zero-length block only plays its notes

    // Routing, FX, solo/mute, metering. Channels 0-1: Main Mix; channel 2 + i: Bus i + 1.
    perChannelMixer->process(engine.getMultiChannelBuffer(), mixerOutputBuffer, numSamples);

    if (outputs.mainLeft >= 0)
        buffer.copyFrom(outputs.mainLeft, startSample, mixerOutputBuffer, 0, 0, numSamples);
    if (outputs.mainRight >= 0)
        buffer.copyFrom(outputs.mainRight, startSample, mixerOutputBuffer, 1, 0, numSamples);

    for (int i = 0; i < outputs.numBuses; ++i)
        if (const int channel = outputs.bus[static_cast<size_t>(i)]; channel >= 0)
            buffer.copyFrom(channel, startSample, mixerOutputBuffer, 2 + i, 0, numSamples);
}

bool FlamAudioProcessor::hasEditor() const
{
    return true;
}

juce::AudioProcessorEditor* FlamAudioProcessor::createEditor()
{
    // Covers hosts that open the editor before the first prepareToPlay.
    kitLifecycle->requestDefaultIfIdle();
    return new FlamAudioProcessorEditor(*this);
}

// ============================================================================
// Kit lifecycle

void FlamAudioProcessor::loadKit(const juce::File& kitFile)
{
    kitLifecycle->requestLoad(kitFile);
}

KitSnapshot FlamAudioProcessor::getKitSnapshot() const
{
    return kitLifecycle->getSnapshot();
}

bool FlamAudioProcessor::waitForKitLoad(int timeoutMs) const
{
    return kitLifecycle->waitUntilIdle(timeoutMs);
}

void FlamAudioProcessor::setKitLocations(KitLocations locations)
{
    kitLifecycle->setLocations(std::move(locations));
}

void FlamAudioProcessor::rescanKitVariants()
{
    kitLifecycle->rescanVariants();
}

void FlamAudioProcessor::setOfflineKitWaitTimeout(int milliseconds)
{
    kitLifecycle->setOfflineWaitTimeout(milliseconds);
}

// ============================================================================
// State
//
// Version 2 (current):
//   <FlamKitSession version="2">
//     <FLAM .../>                APVTS parameters (the whole v1 blob)
//     <Kit path name dirName/>   omitted while the session has no kit choice. An installed
//                                repository variant also writes kitId, depth, sampleRate (of the
//                                variant at path) and sessionSampleRate (host rate when saved).
//                                Older builds ignore them; states without them still load.
//     <MixerState .../>          Mixer::getState()
//   </FlamKitSession>
// Version 1 (legacy): a bare <FLAM .../> APVTS tree. It restores the parameters, and the kit
// comes from the default, as it did when the editor picked it.

void FlamAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    juce::ValueTree session(stateType);
    session.setProperty("version", stateVersion, nullptr);
    session.appendChild(parameters.copyState(), nullptr);
    kitLifecycle->writeState(session);

    if (auto xml = session.createXml())
        copyXmlToBinary(*xml, destData);
}

void FlamAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    const std::unique_ptr<juce::XmlElement> xmlState(getXmlFromBinary(data, sizeInBytes));
    if (xmlState == nullptr)
        return;

    const auto paramsType = parameters.state.getType();

    // Version 1: plain APVTS state.
    if (xmlState->hasTagName(paramsType))
    {
        parameters.replaceState(juce::ValueTree::fromXml(*xmlState));
        kitLifecycle->requestDefaultIfIdle();
        return;
    }

    if (!xmlState->hasTagName(stateType))
        return;

    // Version 2+. Children are looked up by type, so a newer version that only adds nodes
    // still restores here.
    const auto session = juce::ValueTree::fromXml(*xmlState);

    if (const auto params = session.getChildWithName(paramsType); params.isValid())
        parameters.replaceState(params.createCopy());

    const auto reference = KitReference::fromValueTree(session.getChildWithName(KitReference::treeType));

    if (reference.isEmpty())
    {
        // The session never chose a kit: keep the current one, or start the default. Its
        // master section still applies (channel strips belong to a kit, and it had none).
        kitLifecycle->applyMasterState(session.getChildWithName("MixerState"));
        kitLifecycle->requestDefaultIfIdle();
        return;
    }

    // The restored kit always wins over the default. Its mixer state is applied once the mixer
    // is configured for the kit's channels (or for the saved layout, if the kit is missing).
    kitLifecycle->requestRestore(reference, session.getChildWithName("MixerState"));
}

juce::AudioProcessorValueTreeState::ParameterLayout FlamAudioProcessor::createParameterLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "humanization", "Humanization", 
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 
        0.0f));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "master_volume", "Master Volume", 
        juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 
        0.0f, "dB"));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "close_volume", "Close Mics", 
        juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 
        0.0f, "dB"));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "overhead_volume", "Overhead Mics", 
        juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 
        -6.0f, "dB"));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "room_volume", "Room Mics", 
        juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 
        -12.0f, "dB"));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "ambient_volume", "Ambient Mics", 
        juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 
        -18.0f, "dB"));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "bleed_amount", "Mic Bleed", 
        juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f), 
        0.2f));

    layout.add(std::make_unique<juce::AudioParameterInt>(
        "polyphony", "Max Polyphony", 
        1, 128, 64));

    layout.add(std::make_unique<juce::AudioParameterBool>(
        "round_robin", "Round Robin",
        true));

    // Input gain
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "input_gain", "Input Gain",
        juce::NormalisableRange<float>(-24.0f, 24.0f, 0.1f),
        0.0f, "dB"));

    // 10-band EQ (standard graphic EQ frequencies)
    layout.add(std::make_unique<juce::AudioParameterBool>(
        "eq_enabled", "EQ Enabled",
        false));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_31hz", "EQ 31 Hz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_62hz", "EQ 62 Hz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_125hz", "EQ 125 Hz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_250hz", "EQ 250 Hz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_500hz", "EQ 500 Hz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_1khz", "EQ 1 kHz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_2khz", "EQ 2 kHz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_4khz", "EQ 4 kHz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_8khz", "EQ 8 kHz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "eq_16khz", "EQ 16 kHz",
        juce::NormalisableRange<float>(-12.0f, 12.0f, 0.1f),
        0.0f, "dB"));

    // Compressor parameters
    layout.add(std::make_unique<juce::AudioParameterBool>(
        "comp_enabled", "Compressor Enabled",
        false));

    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_attack", "Compressor Attack",
        juce::NormalisableRange<float>(0.1f, 100.0f, 0.1f, 0.3f),
        10.0f, "ms"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_release", "Compressor Release",
        juce::NormalisableRange<float>(10.0f, 1000.0f, 1.0f, 0.3f),
        100.0f, "ms"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_hold", "Compressor Hold",
        juce::NormalisableRange<float>(0.0f, 100.0f, 0.1f),
        0.0f, "ms"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_threshold", "Compressor Threshold",
        juce::NormalisableRange<float>(-60.0f, 0.0f, 0.1f),
        -20.0f, "dB"));
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_ratio", "Compressor Ratio",
        juce::NormalisableRange<float>(1.0f, 20.0f, 0.1f, 0.3f),
        4.0f, ":1"));
    // comp_lookahead was removed (FLA-73): SimpleCompressor::setLookahead() was a no-op stub.
    // APVTS gracefully ignores this key in pre-FLA-73 saved states (unknown params are skipped).
    layout.add(std::make_unique<juce::AudioParameterFloat>(
        "comp_makeup_gain", "Compressor Makeup Gain",
        juce::NormalisableRange<float>(-20.0f, 20.0f, 0.1f),
        0.0f, "dB"));

    return layout;
}

void FlamAudioProcessor::updateEngineParameters()
{
    if (humanizationParam)
        engine.setHumanizationAmount(humanizationParam->get());

    // Mirror APVTS master params into the audible Mixer master section.
    // All Mixer setters store into std::atomics — safe to call from the message thread.
    if (perChannelMixer)
    {
        if (masterVolumeParam)
            perChannelMixer->setMasterVolume(masterVolumeParam->get());

        if (eqBypassParam)
            perChannelMixer->setMasterEQEnabled(eqBypassParam->get());

        // Only a gain that changed: setting a band (even to its current gain) makes the EQ
        // recompute its filter coefficients on the next block, which allocates (in the DSP).
        const std::array<juce::AudioParameterFloat*, 10> eqBands {
            eq31HzParam, eq62HzParam, eq125HzParam, eq250HzParam, eq500HzParam,
            eq1kHzParam, eq2kHzParam, eq4kHzParam, eq8kHzParam, eq16kHzParam
        };
        for (int band = 0; band < static_cast<int>(eqBands.size()); ++band)
            if (auto* param = eqBands[static_cast<size_t>(band)])
                if (const float gain = param->get(); !juce::exactlyEqual(gain, perChannelMixer->getMasterEQBandGain(band)))
                    perChannelMixer->setMasterEQBandGain(band, gain);

        if (compBypassParam)     perChannelMixer->setMasterCompressorEnabled(compBypassParam->get());
        if (compAttackParam)     perChannelMixer->setMasterCompressorAttack(compAttackParam->get());
        if (compReleaseParam)    perChannelMixer->setMasterCompressorRelease(compReleaseParam->get());
        if (compThresholdParam)  perChannelMixer->setMasterCompressorThreshold(compThresholdParam->get());
        if (compRatioParam)      perChannelMixer->setMasterCompressorRatio(compRatioParam->get());
        if (compMakeupGainParam) perChannelMixer->setMasterCompressorMakeupGain(compMakeupGainParam->get());
    }

    if (auto* voiceManager = engine.getVoiceManager())
    {
        if (polyphonyParam)
            voiceManager->setPolyphony(polyphonyParam->get());

        if (roundRobinParam)
            voiceManager->setRoundRobinEnabled(roundRobinParam->get());
    }
}

} // namespace flam

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new flam::FlamAudioProcessor();
}