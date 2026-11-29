// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

// Kit folders must survive being moved, zipped or shared: saveKit() writes sample
// paths relative to flamkit.yaml, the loader accepts '/' and '\' separators, and
// FlamForge's exporter produces a self-contained folder.

#include <juce_core/juce_core.h>
#include <juce_audio_formats/juce_audio_formats.h>

#include "Formats/FlamKitLoader.h"
#include "FlamForge/KitExporter.h"

#include <cmath>

namespace flam {

namespace {

// Tiny 2-channel, 24-bit test WAV.
bool writeTestWav(const juce::File& file, int numSamples = 64)
{
    if (!file.getParentDirectory().createDirectory())
        return false;

    juce::AudioBuffer<float> buffer(2, numSamples);
    for (int ch = 0; ch < 2; ++ch)
        for (int s = 0; s < numSamples; ++s)
            buffer.setSample(ch, s, 0.5f * std::sin(0.3f * static_cast<float>(s + ch)));

    file.deleteFile();
    std::unique_ptr<juce::FileOutputStream> stream(file.createOutputStream());
    if (stream == nullptr)
        return false;

    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatWriter> writer(
        wav.createWriterFor(stream.get(), 48000.0, 2, 24, {}, 0));
    if (writer == nullptr)
        return false;
    stream.release();   // the writer owns it now

    return writer->writeFromAudioSampleBuffer(buffer, 0, numSamples);
}

juce::File makeScratchDir(const juce::String& name)
{
    auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                   .getNonexistentChildFile(name, "", false);
    dir.createDirectory();
    return dir;
}

// The `sampleFile:` values in a kit file, as written.
juce::StringArray sampleFileValues(const juce::File& kitFile)
{
    juce::StringArray values;
    juce::StringArray lines;
    lines.addLines(kitFile.loadFileAsString());
    for (const auto& line : lines)
    {
        const auto trimmed = line.trim().trimCharactersAtStart("- ");
        if (trimmed.startsWith("sampleFile:"))
            values.add(trimmed.fromFirstOccurrenceOf("sampleFile:", false, false).trim().unquoted()
                           .replace("\\\\", "\\"));   // undo saveKit's double-quote escaping
    }
    return values;
}

// A valid one-piece kit with one layer per file.
DrumKit makeOnePieceKit(const std::vector<juce::File>& samples)
{
    DrumKit kit;
    kit.name = "Test Kit";
    DrumPiece piece;
    piece.name = "Kick";
    piece.midiNote = 36;
    Articulation art;
    art.name = "Center";
    for (const auto& file : samples)
    {
        SampleLayer layer;
        layer.sampleFile = file;
        art.layers.push_back(layer);
    }
    piece.articulations.push_back(art);
    kit.pieces.push_back(piece);
    return kit;
}

} // namespace

class KitPortabilityTest : public juce::UnitTest
{
public:
    KitPortabilityTest() : juce::UnitTest("Kit portability", "Formats") {}

    void runTest() override
    {
        testSavedKitSurvivesMove();
        testBackslashRelativePathsLoad();
        testLegacyAbsolutePathsLoad();
        testFileOutsideKitStaysLoadableAndIsReported();
        testFlamForgeExportIsSelfContained();
        testPathsStartingWithTildeStayRelative();
        testBackslashInFileNameIsReported();
    }

private:
    void testSavedKitSurvivesMove()
    {
        beginTest("Saved kit loads after its folder is moved");

        auto scratch = makeScratchDir("flamkit_move");
        const auto kitDir = scratch.getChildFile("Original").getChildFile("My Kit");
        const auto kitFile = kitDir.getChildFile("flamkit.yaml");

        DrumKit kit;
        kit.name = "Portable Kit";
        kit.channelNames = { "L", "R" };
        kit.coverImageFile = kitDir.getChildFile("cover.png");
        expect(kit.coverImageFile.create().wasOk());

        DrumPiece kick;
        kick.name = "Kick";
        kick.midiNote = 36;
        Articulation art;
        art.name = "Center";
        const juce::StringArray samples { "Samples/Kick/kick_v040_rr00.wav",
                                          "Samples/Kick/kick_v040_rr01.wav",
                                          "Samples/Kick/Hard Hits/kick_v120_rr00.wav" };
        for (int i = 0; i < samples.size(); ++i)
        {
            SampleLayer layer;
            layer.sampleFile = kitDir.getChildFile(samples[i]);
            expect(writeTestWav(layer.sampleFile), "could not write " + samples[i]);
            layer.velocityMin = i < 2 ? 0.0f : 0.5f;
            layer.velocityMax = i < 2 ? 0.5f : 1.0f;
            layer.roundRobinGroup = i < 2 ? i : 0;
            art.layers.push_back(layer);
        }
        kick.articulations.push_back(art);
        kit.pieces.push_back(kick);

        FlamKitLoader loader;
        expect(loader.saveKit(kit, kitFile), "saveKit: " + loader.getLastError());
        expect(loader.getNonPortablePaths().isEmpty());

        // Every path is written relative, '/'-separated, and never mentions where the kit was saved.
        const auto text = kitFile.loadFileAsString();
        expect(!text.contains(scratch.getFullPathName()), "YAML must not contain absolute paths:\n" + text);
        expect(text.contains("coverImage: \"cover.png\""), text);
        const auto written = sampleFileValues(kitFile);
        expect(written == samples, "written sample paths: " + written.joinIntoString(", "));

        // Move the whole folder somewhere else and remove the original location.
        const auto movedDir = scratch.getChildFile("Elsewhere").getChildFile("Renamed Kit");
        expect(movedDir.getParentDirectory().createDirectory());
        expect(kitDir.moveFileTo(movedDir), "could not move the kit folder");
        scratch.getChildFile("Original").deleteRecursively();

        auto loaded = loader.loadKit(movedDir.getChildFile("flamkit.yaml"));
        expect(loaded != nullptr, "moved kit failed to load: " + loader.getLastError());
        if (loaded)
        {
            expectEquals(loaded->getTotalSampleCount(), samples.size());
            for (const auto& layer : loaded->pieces[0].articulations[0].layers)
            {
                expect(layer.sampleFile.existsAsFile(), "missing after move: " + layer.sampleFile.getFullPathName());
                expect(layer.sampleFile.isAChildOf(movedDir), "not resolved inside the moved folder: "
                                                              + layer.sampleFile.getFullPathName());
            }
            expect(loaded->coverImageFile == movedDir.getChildFile("cover.png"), loaded->coverImageFile.getFullPathName());
            expect(loaded->coverImageFile.existsAsFile());
        }

        scratch.deleteRecursively();
    }

    void testBackslashRelativePathsLoad()
    {
        beginTest("Relative paths with '\\' separators (authored on Windows) load");

        auto kitDir = makeScratchDir("flamkit_backslash");
        expect(writeTestWav(kitDir.getChildFile("Samples/Snare/snare_a.wav")));
        expect(writeTestWav(kitDir.getChildFile("Samples/Snare/snare_b.wav")));
        expect(kitDir.getChildFile("Art/cover.png").create().wasOk());

        // Single-quoted and plain YAML scalars keep backslashes literally;
        // double-quoted ones need them escaped. Cover all three spellings.
        const auto kitFile = kitDir.getChildFile("flamkit.yaml");
        kitFile.replaceWithText(
            "formatVersion: 1\n"
            "name: \"Windows Kit\"\n"
            "coverImage: 'Art\\cover.png'\n"
            "pieces:\n"
            "  - name: \"Snare\"\n"
            "    midiNote: 38\n"
            "    articulations:\n"
            "      - name: \"Center\"\n"
            "        layers:\n"
            "          - sampleFile: 'Samples\\Snare\\snare_a.wav'\n"
            "          - sampleFile: Samples\\Snare\\snare_b.wav\n"
            "          - sampleFile: \"Samples\\\\Snare/snare_a.wav\"\n");

        FlamKitLoader loader;
        auto kit = loader.loadKit(kitFile);
        expect(kit != nullptr, loader.getLastError());
        if (kit)
        {
            const auto& layers = kit->pieces[0].articulations[0].layers;
            expectEquals((int) layers.size(), 3);
            expect(layers[0].sampleFile == kitDir.getChildFile("Samples/Snare/snare_a.wav"), layers[0].sampleFile.getFullPathName());
            expect(layers[1].sampleFile == kitDir.getChildFile("Samples/Snare/snare_b.wav"), layers[1].sampleFile.getFullPathName());
            expect(layers[2].sampleFile == kitDir.getChildFile("Samples/Snare/snare_a.wav"), layers[2].sampleFile.getFullPathName());
            for (const auto& layer : layers)
                expect(layer.sampleFile.existsAsFile(), layer.sampleFile.getFullPathName());
            expect(kit->coverImageFile.existsAsFile(), kit->coverImageFile.getFullPathName());

            // Saving normalises them to '/'.
            expect(loader.saveKit(*kit, kitFile), loader.getLastError());
            for (const auto& value : sampleFileValues(kitFile))
                expect(!value.containsChar('\\'), "saved path still has a backslash: " + value);
        }

        kitDir.deleteRecursively();
    }

    void testLegacyAbsolutePathsLoad()
    {
        beginTest("Legacy kits with absolute sample paths still load");

        auto scratch = makeScratchDir("flamkit_legacy");
        const auto wavFile = scratch.getChildFile("Kit/Samples/kick.wav");
        expect(writeTestWav(wavFile));

        const auto kitFile = scratch.getChildFile("Kit/flamkit.yaml");
        kitFile.replaceWithText(
            "name: \"Old FlamForge Export\"\n"
            "pieces:\n"
            "  - name: \"Kick\"\n"
            "    midiNote: 36\n"
            "    articulations:\n"
            "      - name: \"default\"\n"
            "        layers:\n"
            "          - sampleFile: \"" + wavFile.getFullPathName().replace("\\", "\\\\") + "\"\n");

        FlamKitLoader loader;
        auto kit = loader.loadKit(kitFile);
        expect(kit != nullptr, loader.getLastError());
        if (kit)
        {
            expectEquals(kit->formatVersion, 1);
            const auto& layer = kit->pieces[0].articulations[0].layers[0];
            expect(layer.sampleFile == wavFile, layer.sampleFile.getFullPathName());
            expect(layer.sampleFile.existsAsFile());

            // Re-saving a legacy kit whose samples sit inside its folder makes it portable.
            expect(loader.saveKit(*kit, kitFile), loader.getLastError());
            expect(loader.getNonPortablePaths().isEmpty());
            expect(sampleFileValues(kitFile) == juce::StringArray { "Samples/kick.wav" },
                   sampleFileValues(kitFile).joinIntoString(", "));
        }

        scratch.deleteRecursively();
    }

    void testFileOutsideKitStaysLoadableAndIsReported()
    {
        beginTest("A sample outside the kit folder is saved absolute and reported");

        auto scratch = makeScratchDir("flamkit_outside");
        const auto kitDir = scratch.getChildFile("Kit");
        const auto inside = kitDir.getChildFile("Samples/in.wav");
        const auto outside = scratch.getChildFile("Shared Samples/out.wav");
        expect(writeTestWav(inside));
        expect(writeTestWav(outside));

        DrumKit kit;
        kit.name = "Mixed Kit";
        DrumPiece piece;
        piece.name = "Tom";
        piece.midiNote = 45;
        Articulation art;
        art.name = "Center";
        SampleLayer a; a.sampleFile = inside;  a.velocityMax = 0.5f;
        SampleLayer b; b.sampleFile = outside; b.velocityMin = 0.5f;
        art.layers = { a, b };
        piece.articulations.push_back(art);
        kit.pieces.push_back(piece);

        const auto kitFile = kitDir.getChildFile("flamkit.yaml");
        FlamKitLoader loader;
        expect(loader.saveKit(kit, kitFile), loader.getLastError());
        expectEquals(loader.getNonPortablePaths().size(), 1);
        expect(loader.getNonPortablePaths()[0] == outside);
        juce::StringArray expected;
        expected.add("Samples/in.wav");
        expected.add(outside.getFullPathName());
        expect(sampleFileValues(kitFile) == expected, sampleFileValues(kitFile).joinIntoString(", "));

        auto loaded = loader.loadKit(kitFile);
        expect(loaded != nullptr, loader.getLastError());
        if (loaded)
            for (const auto& layer : loaded->pieces[0].articulations[0].layers)
                expect(layer.sampleFile.existsAsFile(), layer.sampleFile.getFullPathName());

        // A later save of a fully portable kit clears the report.
        kit.pieces[0].articulations[0].layers.pop_back();
        expect(loader.saveKit(kit, kitFile), loader.getLastError());
        expect(loader.getNonPortablePaths().isEmpty());

        scratch.deleteRecursively();
    }

    void testFlamForgeExportIsSelfContained()
    {
        beginTest("FlamForge export writes relative paths and survives a move");

        auto makeCapture = [] (const juce::String& name)
        {
            flamforge::PieceCapture capture;
            capture.name = name;
            for (int i = 0; i < 6; ++i)
            {
                flamforge::CapturedHit hit;
                hit.sampleRate = 48000.0;
                hit.midiVelocity = 20 + i * 20;
                const float amp = 0.1f + 0.15f * static_cast<float>(i);
                hit.peakDb = juce::Decibels::gainToDecibels(amp);
                hit.audio.setSize(2, 480);
                for (int ch = 0; ch < 2; ++ch)
                    for (int s = 0; s < 480; ++s)
                        hit.audio.setSample(ch, s, amp * std::sin(0.2f * static_cast<float>(s)));
                capture.hits.push_back(std::move(hit));
            }
            return capture;
        };

        auto scratch = makeScratchDir("flamkit_export");
        const std::vector<flamforge::PieceCapture> captures { makeCapture("Kick"), makeCapture("Snare") };
        const auto result = flamforge::exportKit("Export Test", captures, flamforge::SynthOptions{},
                                                 scratch.getChildFile("out"), { "Close", "Room" });
        expect(result.ok, result.message);
        expect(result.nonPortablePaths.isEmpty(), result.nonPortablePaths.joinIntoString(", "));
        expect(!result.message.contains("Warning"), result.message);
        if (!result.ok)
        {
            scratch.deleteRecursively();
            return;
        }

        const auto values = sampleFileValues(result.kitYaml);
        expectEquals(values.size(), result.wavCount);
        for (const auto& value : values)
        {
            expect(!juce::File::isAbsolutePath(value), "absolute path in export: " + value);
            expect(value.startsWith("Samples/"), value);
            expect(!value.containsChar('\\'), value);
        }
        expect(!result.kitYaml.loadFileAsString().contains(scratch.getFullPathName()),
               "export YAML mentions the export location");
        expect(result.kitYaml.loadFileAsString().startsWith("formatVersion: 1\n"));

        // The exported folder is self-contained: move it and load it from there.
        const auto movedDir = scratch.getChildFile("shared").getChildFile("Export Test (copy)");
        expect(movedDir.getParentDirectory().createDirectory());
        expect(result.kitYaml.getParentDirectory().moveFileTo(movedDir));
        scratch.getChildFile("out").deleteRecursively();

        FlamKitLoader loader;
        auto kit = loader.loadKit(movedDir.getChildFile("flamkit.yaml"));
        expect(kit != nullptr, loader.getLastError());
        if (kit)
        {
            expectEquals(kit->getTotalSampleCount(), result.wavCount);
            for (const auto& piece : kit->pieces)
                for (const auto& art : piece.articulations)
                    for (const auto& layer : art.layers)
                        expect(layer.sampleFile.existsAsFile(), "missing: " + layer.sampleFile.getFullPathName());
            expect(kit->channelNames == std::vector<juce::String> { "Close", "Room" }, "channel labels");
        }

        scratch.deleteRecursively();
    }

    void testPathsStartingWithTildeStayRelative()
    {
        beginTest("Relative paths starting with '~' are saved with ./ and reload after a move");

        // getChildFile() itself reads a leading '~' as a home directory, hence "./" here too.
        auto scratch = makeScratchDir("flamkit_tilde");
        const auto kitDir = scratch.getChildFile("Kit");
        const auto inFolder = kitDir.getChildFile("./~takes/kick.wav");
        const auto atRoot = kitDir.getChildFile("./~kick.wav");
        expect(writeTestWav(inFolder));
        expect(writeTestWav(atRoot));

        const auto kitFile = kitDir.getChildFile("flamkit.yaml");
        FlamKitLoader loader;
        expect(loader.saveKit(makeOnePieceKit({ inFolder, atRoot }), kitFile), loader.getLastError());
        expect(loader.getNonPortablePaths().isEmpty());
        juce::StringArray expected;
        expected.add("./~takes/kick.wav");
        expected.add("./~kick.wav");
        expect(sampleFileValues(kitFile) == expected, sampleFileValues(kitFile).joinIntoString(", "));

        const auto movedDir = scratch.getChildFile("Moved Kit");
        expect(kitDir.moveFileTo(movedDir));

        auto loaded = loader.loadKit(movedDir.getChildFile("flamkit.yaml"));
        expect(loaded != nullptr, loader.getLastError());
        if (loaded)
        {
            const auto& layers = loaded->pieces[0].articulations[0].layers;
            expect(layers[0].sampleFile == movedDir.getChildFile("./~takes/kick.wav"), layers[0].sampleFile.getFullPathName());
            expect(layers[1].sampleFile == movedDir.getChildFile("./~kick.wav"), layers[1].sampleFile.getFullPathName());
            for (const auto& layer : layers)
                expect(layer.sampleFile.existsAsFile(), layer.sampleFile.getFullPathName());
        }

        // Hand-written spellings: Windows ".\" and, on macOS/Linux, a genuine home-directory path.
        movedDir.getChildFile("flamkit.yaml").replaceWithText(
            "name: \"Tilde Kit\"\n"
            "pieces:\n"
            "  - name: \"Kick\"\n"
            "    midiNote: 36\n"
            "    articulations:\n"
            "      - name: \"Center\"\n"
            "        layers:\n"
            "          - sampleFile: '.\\~takes\\kick.wav'\n"
            "          - sampleFile: \"~/flamkit_home_probe.wav\"\n");
        loaded = loader.loadKit(movedDir.getChildFile("flamkit.yaml"));
        expect(loaded != nullptr, loader.getLastError());
        if (loaded)
        {
            const auto& layers = loaded->pieces[0].articulations[0].layers;
            expect(layers[0].sampleFile == movedDir.getChildFile("./~takes/kick.wav"), layers[0].sampleFile.getFullPathName());
            if (juce::File::getSeparatorChar() == '/')
            {
                const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);
                expect(layers[1].sampleFile == home.getChildFile("flamkit_home_probe.wav"),
                       layers[1].sampleFile.getFullPathName());
            }
        }

        scratch.deleteRecursively();
    }

    void testBackslashInFileNameIsReported()
    {
        beginTest("On macOS/Linux a file name containing '\\' is saved absolute and reported");

        // Windows cannot create such a name, so there is nothing to test there.
        if (juce::File::getSeparatorChar() != '/')
            return;

        auto scratch = makeScratchDir("flamkit_backslash_name");
        const auto kitDir = scratch.getChildFile("Kit");
        const auto normal = kitDir.getChildFile("Samples/normal.wav");
        const auto odd = kitDir.getChildFile("Samples").getChildFile("odd\\name.wav");
        expect(writeTestWav(normal));
        expect(writeTestWav(odd));
        expect(odd.existsAsFile() && odd.getFileName() == "odd\\name.wav", odd.getFullPathName());

        const auto kitFile = kitDir.getChildFile("flamkit.yaml");
        FlamKitLoader loader;
        expect(loader.saveKit(makeOnePieceKit({ normal, odd }), kitFile), loader.getLastError());
        expectEquals(loader.getNonPortablePaths().size(), 1);
        expect(loader.getNonPortablePaths()[0] == odd);

        // Never the wrong relative path "Samples/odd/name.wav".
        juce::StringArray expected;
        expected.add("Samples/normal.wav");
        expected.add(odd.getFullPathName());
        expect(sampleFileValues(kitFile) == expected, sampleFileValues(kitFile).joinIntoString(", "));

        auto loaded = loader.loadKit(kitFile);
        expect(loaded != nullptr, loader.getLastError());
        if (loaded)
        {
            const auto& layers = loaded->pieces[0].articulations[0].layers;
            expect(layers[1].sampleFile == odd, layers[1].sampleFile.getFullPathName());
            for (const auto& layer : layers)
                expect(layer.sampleFile.existsAsFile(), layer.sampleFile.getFullPathName());
        }

        scratch.deleteRecursively();
    }
};

static KitPortabilityTest kitPortabilityTest;

} // namespace flam
