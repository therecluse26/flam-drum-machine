// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include <memory>
#include <vector>

namespace flam {

// The flamkit.yaml schema version (top-level `formatVersion`). FlamKitLoader reads
// files of this version and older, and saveKit() always writes this version.
// See FeatureSpecs/FlamKitFormat.md for when it is bumped.
inline constexpr int FLAMKIT_FORMAT_VERSION = 1;

struct SampleLayer
{
    juce::File sampleFile;
    float velocityMin{0.0f};
    float velocityMax{1.0f};
    float gain{1.0f};
    int roundRobinGroup{0};

    // Hybrid streaming: preload buffer + metadata
    std::shared_ptr<juce::AudioBuffer<float>> preloadBuffer;  // First PRELOAD_MS (100ms) cached in RAM
    double sourceSampleRate{44100.0};
    juce::int64 totalSampleLength{0};  // Total length of full sample file

    // Legacy full-buffer loading (will be removed after migration)
    std::shared_ptr<juce::AudioBuffer<float>> loadedSampleBuffer;
};

struct Articulation
{
    juce::String name;
    std::vector<SampleLayer> layers;
    int chokeGroup{-1};
    float attackTime{0.001f};
    float holdTime{0.0f};
    float decayTime{0.1f};
    float sustainLevel{1.0f};
    float releaseTime{0.05f};
};

struct DrumPiece
{
    juce::String name;
    int midiNote{60};
    std::vector<Articulation> articulations;
    
    struct MicChannel
    {
        juce::String name;
        float gain{1.0f};
        float pan{0.0f};
        float delay{0.0f};
    };
    
    std::vector<MicChannel> micChannels;
};

struct DrumKit
{
    // Schema version the kit file declared (1 when the key is absent).
    int formatVersion{FLAMKIT_FORMAT_VERSION};

    juce::String name;
    juce::String author;
    juce::String version;
    juce::String description;
    juce::File coverImageFile;
    std::vector<juce::String> tags;

    // Channel definitions from YAML
    std::vector<juce::String> channelNames;

    std::vector<DrumPiece> pieces;

    struct GlobalSettings
    {
        float masterGain{1.0f};
        int maxPolyphony{64};
        bool useRoundRobin{true};
        float defaultHumanization{0.0f};
    } settings;

    // Computed metadata
    int getTotalSampleCount() const
    {
        int count = 0;
        for (const auto& piece : pieces)
            for (const auto& articulation : piece.articulations)
                count += static_cast<int>(articulation.layers.size());
        return count;
    }

    int getDrumPieceCount() const
    {
        return static_cast<int>(pieces.size());
    }
};

class FlamKitLoader
{
public:
    FlamKitLoader();
    ~FlamKitLoader();
    
    // Sample and cover paths in the returned kit are absolute.
    std::unique_ptr<DrumKit> loadKit(const juce::File& kitFile);

    // Writes `formatVersion: FLAMKIT_FORMAT_VERSION`. Each sample/cover file inside
    // kitFile's directory tree is written relative to it with '/' separators, so the
    // kit folder can be moved or shared. A file outside that tree is written as an
    // absolute path (the kit still loads on this machine but breaks if moved) and
    // is listed in getNonPortablePaths().
    bool saveKit(const DrumKit& kit, const juce::File& kitFile);

    juce::String getLastError() const { return lastError; }

    // Files the last saveKit() call had to write as absolute paths.
    const juce::Array<juce::File>& getNonPortablePaths() const { return nonPortablePaths; }

private:
    juce::String lastError;
    juce::Array<juce::File> nonPortablePaths;

    std::unique_ptr<DrumKit> parseYamlKit(const juce::String& content, const juce::File& kitFile);

    juce::String serializeKitToYaml(const DrumKit& kit, const juce::File& kitFile);
    juce::String pathForKitFile(const juce::File& file, const juce::File& kitDirectory);

    bool validateKit(const DrumKit& kit);
    juce::File resolveRelativePath(const juce::File& kitFile, const juce::String& relativePath);
    
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FlamKitLoader)
};

} // namespace flam