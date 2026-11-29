// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// Mixer::getState / setState round trip: every master and per-channel field, at several
// channel counts, through XML the way the plugin session stores it.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/catch_approx.hpp>

#include <juce_data_structures/juce_data_structures.h>

#include "MixerTestValues.h"

#include <limits>

using namespace mixer_test;

namespace {

// Same path the plugin session takes: ValueTree -> XML text -> ValueTree.
juce::ValueTree throughXml(const juce::ValueTree& tree)
{
    const auto xml = tree.createXml();
    REQUIRE(xml != nullptr);
    const auto parsed = juce::parseXML(xml->toString());
    REQUIRE(parsed != nullptr);
    return juce::ValueTree::fromXml(*parsed);
}

ChannelValues renamed(ChannelValues v, const juce::String& name)
{
    v.name = name;
    return v;
}

} // namespace

TEST_CASE("Mixer state round-trips every master and channel field", "[mixer][state]")
{
    const int numChannels = GENERATE(1, 2, 4, 8, 16);
    INFO("channels: " << numChannels);

    Mixer source;
    source.setNumChannels(numChannels, namesFor(numChannels));
    source.prepareToPlay(48000.0, 256);
    applyMaster(source);
    for (int ch = 0; ch < numChannels; ++ch)
        applyChannel(source, ch, valuesFor(ch));

    // Sanity: the values were accepted as set (otherwise the round trip proves nothing).
    checkMaster(source);
    for (int ch = 0; ch < numChannels; ++ch)
        checkChannel(source, ch, valuesFor(ch));

    const auto saved = throughXml(source.getState());

    // The saved layout is recoverable on its own (used when the kit is missing).
    const auto savedNames = Mixer::getChannelNamesFromState(saved);
    REQUIRE(static_cast<int>(savedNames.size()) == numChannels);
    CHECK(savedNames == namesFor(numChannels));

    Mixer restored;
    restored.setNumChannels(numChannels, savedNames);
    restored.prepareToPlay(44100.0, 512);
    restored.setState(saved);

    CHECK(restored.getNumChannels() == numChannels);
    checkMaster(restored);
    for (int ch = 0; ch < numChannels; ++ch)
        checkChannel(restored, ch, valuesFor(ch));

    // A second generation is identical to the first.
    CHECK(throughXml(restored.getState()).isEquivalentTo(saved));
}

TEST_CASE("Mixer setState matches channels by index and leaves extras alone", "[mixer][state]")
{
    Mixer source;
    source.setNumChannels(4, namesFor(4));
    for (int ch = 0; ch < 4; ++ch)
        applyChannel(source, ch, valuesFor(ch));

    // Fewer channels than saved: the first two get their settings, the rest is ignored.
    Mixer smaller;
    smaller.setNumChannels(2, { "A", "B" });
    smaller.setState(source.getState());
    CHECK(smaller.getNumChannels() == 2);
    checkChannel(smaller, 0, renamed(valuesFor(0), "A"));
    checkChannel(smaller, 1, renamed(valuesFor(1), "B"));

    // More channels than saved: channel 5 keeps its defaults.
    Mixer larger;
    larger.setNumChannels(6, namesFor(6));
    larger.setState(source.getState());
    checkChannel(larger, 3, valuesFor(3));
    CHECK(larger.getChannelVolume(5) == Approx(0.0f));
    CHECK(larger.getChannelOutput(5) == Mixer::OutputDestination::MainMix);
    CHECK_FALSE(larger.isChannelMute(5));
}

TEST_CASE("Mixer setState sanitises corrupt values", "[mixer][state]")
{
    juce::ValueTree state("MixerState");
    state.setProperty("masterVolume", "nan", nullptr);
    state.setProperty("masterSatMode", 42, nullptr);
    state.setProperty("masterLimiterRelease", std::numeric_limits<double>::infinity(), nullptr);

    juce::ValueTree channel("Channel");
    channel.setProperty("index", 0, nullptr);
    channel.setProperty("outputDest", 99, nullptr);
    channel.setProperty("volume", "not a number", nullptr);
    channel.setProperty("pan", 7.0, nullptr);
    channel.setProperty("satMode", -3, nullptr);
    state.appendChild(channel, nullptr);

    juce::ValueTree outOfRange("Channel");
    outOfRange.setProperty("index", 12, nullptr);
    outOfRange.setProperty("volume", -20.0, nullptr);
    state.appendChild(outOfRange, nullptr);

    Mixer m;
    m.setNumChannels(2, { "L", "R" });
    m.setMasterSaturationMode(1);
    m.setState(state);

    CHECK(m.getMasterVolume() == Approx(0.0f));           // "nan" -> the default, never NaN
    CHECK(m.getMasterSaturationMode() == 2);              // clamped to the last mode
    CHECK(m.getMasterLimiterRelease() == Approx(50.0f));  // inf -> default
    CHECK(m.getChannelOutput(0) == Mixer::OutputDestination::MainMix);
    CHECK(m.getChannelVolume(0) == Approx(0.0f));
    CHECK(m.getChannelPan(0) == Approx(1.0f));            // clamped
    CHECK(m.getChannelSaturationMode(0) == 0);
    CHECK(m.getNumChannels() == 2);                       // index 12 ignored, no growth

    // Wrong root type: ignored entirely.
    m.setChannelVolume(1, -3.0f);
    m.setState(juce::ValueTree("NotAMixer"));
    CHECK(m.getChannelVolume(1) == Approx(-3.0f));
}

TEST_CASE("Mixer::getChannelNamesFromState rebuilds the saved layout", "[mixer][state]")
{
    juce::ValueTree state("MixerState");
    auto addChannel = [&state](int index, const juce::String& name) {
        juce::ValueTree ch("Channel");
        ch.setProperty("index", index, nullptr);
        ch.setProperty("name", name, nullptr);
        state.appendChild(ch, nullptr);
    };

    addChannel(2, "Snare");
    addChannel(0, "Kick");
    addChannel(40, "Bogus");  // beyond maxChannels: dropped

    const auto names = Mixer::getChannelNamesFromState(state);
    REQUIRE(names.size() == 3);
    CHECK(names[0] == "Kick");
    CHECK(names[1] == "Channel 2");  // gap filled
    CHECK(names[2] == "Snare");

    CHECK(Mixer::getChannelNamesFromState(juce::ValueTree("MixerState")).empty());
    CHECK(Mixer::getChannelNamesFromState(juce::ValueTree()).empty());
}

TEST_CASE("Mixer setNumChannels clamps to the supported range", "[mixer][state]")
{
    Mixer m;
    m.setNumChannels(40, {});
    CHECK(m.getNumChannels() == Mixer::maxChannels);
    CHECK(m.getBusName(Mixer::maxChannels) == "Channel " + juce::String(Mixer::maxChannels));

    m.setNumChannels(-1, {});
    CHECK(m.getNumChannels() == 0);
    CHECK(m.getChannelVolume(0) == Approx(0.0f));  // out-of-range reads return the fallback
}
