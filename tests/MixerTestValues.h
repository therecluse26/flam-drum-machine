// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// Shared by MixerStateTest.cpp and PluginStateTest.cpp: distinctive mixer settings to apply
// and check, so a dropped field or an index mix-up in a save/restore round trip shows up.

#pragma once

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "Core/Mixer.h"

namespace mixer_test {

using flam::Mixer;
using Catch::Approx;

constexpr int kBands = 10;

// Relative tolerance plus a small absolute margin: values that pass through a plugin
// parameter are snapped to its step and can land a few ulps off, including around 0.
inline Approx near(double value) { return Approx(value).margin(1.0e-4); }

// Distinct, in-range, non-default values per channel.
struct ChannelValues
{
    juce::String name;
    Mixer::OutputDestination output;
    float volume, pan;
    bool solo, mute;
    bool eqOn;
    float bands[kBands];
    bool satOn;
    float satAmount;
    int satMode;
    bool compOn;
    float threshold, ratio, attack, release, makeup;
};

inline ChannelValues valuesFor(int ch)
{
    ChannelValues v;
    v.name = "Mic " + juce::String(ch + 1);
    v.output = static_cast<Mixer::OutputDestination>((ch * 5 + 1) % 17);  // Main Mix and buses
    v.volume = -1.5f - 2.0f * static_cast<float>(ch);                     // -1.5 .. -31.5 dB
    v.pan = (ch % 2 == 0 ? -1.0f : 1.0f) * 0.125f * static_cast<float>(ch % 8 + 1);
    v.solo = (ch % 3) == 1;
    v.mute = (ch % 4) == 2;
    v.eqOn = (ch % 2) == 0;
    for (int b = 0; b < kBands; ++b)
        v.bands[b] = -11.5f + 0.5f * static_cast<float>((ch + b * 3) % 46);  // -11.5 .. 11.0
    v.satOn = (ch % 2) == 1;
    v.satAmount = 0.0625f * static_cast<float>(ch % 16 + 1);
    v.satMode = ch % 3;
    v.compOn = (ch % 3) != 0;
    v.threshold = -2.5f - 3.0f * static_cast<float>(ch);  // -2.5 .. -47.5
    v.ratio = 1.5f + static_cast<float>(ch);              // 1.5 .. 16.5
    v.attack = 0.5f + 4.0f * static_cast<float>(ch);      // 0.5 .. 60.5
    v.release = 20.0f + 50.0f * static_cast<float>(ch);   // 20 .. 770
    v.makeup = 0.25f + 1.25f * static_cast<float>(ch);    // 0.25 .. 19.0
    return v;
}

inline std::vector<juce::String> namesFor(int numChannels)
{
    std::vector<juce::String> names;
    for (int ch = 0; ch < numChannels; ++ch)
        names.push_back(valuesFor(ch).name);
    return names;
}

inline void applyChannel(Mixer& m, int ch, const ChannelValues& v)
{
    m.setChannelOutput(ch, v.output);
    m.setChannelVolume(ch, v.volume);
    m.setChannelPan(ch, v.pan);
    m.setChannelSolo(ch, v.solo);
    m.setChannelMute(ch, v.mute);
    m.setChannelEQEnabled(ch, v.eqOn);
    for (int b = 0; b < kBands; ++b)
        m.setChannelEQBandGain(ch, b, v.bands[b]);
    m.setChannelSaturationEnabled(ch, v.satOn);
    m.setChannelSaturationAmount(ch, v.satAmount);
    m.setChannelSaturationMode(ch, v.satMode);
    m.setChannelCompressorEnabled(ch, v.compOn);
    m.setChannelCompressorThreshold(ch, v.threshold);
    m.setChannelCompressorRatio(ch, v.ratio);
    m.setChannelCompressorAttack(ch, v.attack);
    m.setChannelCompressorRelease(ch, v.release);
    m.setChannelCompressorMakeupGain(ch, v.makeup);
}

inline void checkChannel(const Mixer& m, int ch, const ChannelValues& v)
{
    INFO("channel " << ch);
    CHECK(m.getBusName(ch + 1) == v.name);
    CHECK(m.getChannelOutput(ch) == v.output);
    CHECK(m.getChannelVolume(ch) == near(v.volume));
    CHECK(m.getChannelPan(ch) == near(v.pan));
    CHECK(m.isChannelSolo(ch) == v.solo);
    CHECK(m.isChannelMute(ch) == v.mute);
    CHECK(m.isChannelEQEnabled(ch) == v.eqOn);
    for (int b = 0; b < kBands; ++b)
        CHECK(m.getChannelEQBandGain(ch, b) == near(v.bands[b]));
    CHECK(m.isChannelSaturationEnabled(ch) == v.satOn);
    CHECK(m.getChannelSaturationAmount(ch) == near(v.satAmount));
    CHECK(m.getChannelSaturationMode(ch) == v.satMode);
    CHECK(m.isChannelCompressorEnabled(ch) == v.compOn);
    CHECK(m.getChannelCompressorThreshold(ch) == near(v.threshold));
    CHECK(m.getChannelCompressorRatio(ch) == near(v.ratio));
    CHECK(m.getChannelCompressorAttack(ch) == near(v.attack));
    CHECK(m.getChannelCompressorRelease(ch) == near(v.release));
    CHECK(m.getChannelCompressorMakeupGain(ch) == near(v.makeup));
}

// Master values. Volume, EQ and compressor are also plugin parameters (on a 0.1 grid), which
// the processor mirrors into the mixer every block — so they are chosen on that grid.
constexpr float kMasterVolume = -4.5f;
constexpr float kMasterCompThreshold = -18.5f;
constexpr float kMasterCompRatio = 6.0f;
constexpr float kMasterCompAttack = 12.5f;
constexpr float kMasterCompRelease = 250.0f;
constexpr float kMasterCompMakeup = 3.5f;

inline float masterBand(int b) { return 0.5f * static_cast<float>(b) - 2.0f; }  // -2.0 .. 2.5

inline void applyMaster(Mixer& m)
{
    m.setMasterVolume(kMasterVolume);
    m.setMasterEQEnabled(true);
    for (int b = 0; b < kBands; ++b)
        m.setMasterEQBandGain(b, masterBand(b));
    m.setMasterSaturationEnabled(true);
    m.setMasterSaturationAmount(0.75f);
    m.setMasterSaturationMode(2);
    m.setMasterCompressorEnabled(true);
    m.setMasterCompressorThreshold(kMasterCompThreshold);
    m.setMasterCompressorRatio(kMasterCompRatio);
    m.setMasterCompressorAttack(kMasterCompAttack);
    m.setMasterCompressorRelease(kMasterCompRelease);
    m.setMasterCompressorMakeupGain(kMasterCompMakeup);
    m.setMasterLimiterEnabled(true);
    m.setMasterLimiterThreshold(-0.5f);
    m.setMasterLimiterRelease(120.0f);
}

inline void checkMaster(const Mixer& m)
{
    CHECK(m.getMasterVolume() == near(kMasterVolume));
    CHECK(m.isMasterEQEnabled());
    for (int b = 0; b < kBands; ++b)
        CHECK(m.getMasterEQBandGain(b) == near(masterBand(b)));
    CHECK(m.isMasterSaturationEnabled());
    CHECK(m.getMasterSaturationAmount() == near(0.75f));
    CHECK(m.getMasterSaturationMode() == 2);
    CHECK(m.isMasterCompressorEnabled());
    CHECK(m.getMasterCompressorThreshold() == near(kMasterCompThreshold));
    CHECK(m.getMasterCompressorRatio() == near(kMasterCompRatio));
    CHECK(m.getMasterCompressorAttack() == near(kMasterCompAttack));
    CHECK(m.getMasterCompressorRelease() == near(kMasterCompRelease));
    CHECK(m.getMasterCompressorMakeupGain() == near(kMasterCompMakeup));
    CHECK(m.isMasterLimiterEnabled());
    CHECK(m.getMasterLimiterThreshold() == near(-0.5f));
    CHECK(m.getMasterLimiterRelease() == near(120.0f));
}

} // namespace mixer_test
