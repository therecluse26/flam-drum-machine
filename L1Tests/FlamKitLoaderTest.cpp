#include <juce_core/juce_core.h>
#include "Formats/FlamKitLoader.h"

#include <functional>
#include <limits>

namespace flam {

// ============================================================================
// YAML fixture helpers
//
// FLA-80 dropped JSON kit support; all test fixtures now use the flamkit.yaml
// (YAML) format that is the sole supported format in v1.0.

static juce::String makeKitYaml(
    const juce::String& name = "Test Kit",
    const juce::String& author = "Test Author",
    int midiNote = 36,
    int chokeGroup = -1,
    int numLayers = 1,
    int numChannels = 0)
{
    juce::String yaml;
    yaml << "name: \"" << name << "\"\n";
    yaml << "author: \"" << author << "\"\n";
    yaml << "version: \"1.0\"\n";
    yaml << "description: \"Unit test fixture\"\n";

    if (numChannels > 0)
    {
        yaml << "channels:\n";
        for (int c = 0; c < numChannels; ++c)
            yaml << "  - name: \"Ch" << juce::String(c + 1) << "\"\n";
    }

    yaml << "settings:\n";
    yaml << "  masterGain: 1.0\n";
    yaml << "  maxPolyphony: 64\n";
    yaml << "  useRoundRobin: true\n";
    yaml << "  defaultHumanization: 0.0\n";

    yaml << "pieces:\n";
    yaml << "  - name: \"Kick\"\n";
    yaml << "    midiNote: " << juce::String(midiNote) << "\n";
    yaml << "    articulations:\n";
    yaml << "      - name: \"Center\"\n";
    yaml << "        chokeGroup: " << juce::String(chokeGroup) << "\n";
    yaml << "        layers:\n";

    for (int i = 0; i < numLayers; ++i)
    {
        const float vMin = (float)i / numLayers;
        const float vMax = (float)(i + 1) / numLayers;
        yaml << "          - velocityMin: " << juce::String(vMin, 4) << "\n";
        yaml << "            velocityMax: " << juce::String(vMax, 4) << "\n";
        yaml << "            gain: 1.0\n";
        yaml << "            roundRobinGroup: " << juce::String(i + 1) << "\n";
    }

    return yaml;
}

// RAII wrapper for a temp .yaml file.
// juce::TemporaryFile is non-copyable and non-movable, so it must be
// constructed in-place — this struct is never returned by value.
struct YamlFixture
{
    juce::TemporaryFile file;
    explicit YamlFixture(const juce::String& content) : file(".yaml")
    {
        file.getFile().replaceWithText(content);
    }
    juce::File get() const { return file.getFile(); }
    JUCE_DECLARE_NON_COPYABLE (YamlFixture)
};

// ============================================================================

class FlamKitLoaderTest : public juce::UnitTest
{
public:
    FlamKitLoaderTest() : juce::UnitTest("FlamKitLoader", "Formats") {}

    void runTest() override
    {
        testMissingFile();
        testUnsupportedExtension();
        testEmptyFile();
        testMalformedYaml();
        testMissingNameFails();
        testNoPiecesFails();
        testEmptyArticulationFails();
        testValidMinimalKit();
        testMidiNoteMapping();
        testVelocityRanges();
        testChokeGroupParsed();
        testRoundRobinGroups();
        testChannelNamesDetection();
        testKitSettings();
        testFormatVersionAbsentMeansOne();
        testFormatVersionOneLoads();
        testFormatVersionTooNewFails();
        testFormatVersionMalformedFails();
        testSaveRoundTripPreservesEveryField();
        testNonFiniteValuesFailToLoad();
        testNonFiniteValuesRefuseToSave();
        testControlCharactersRoundTrip();
    }

private:
    // -------------------------------------------------------------------------
    // Error / edge-case tests
    // -------------------------------------------------------------------------

    void testMissingFile()
    {
        beginTest("Missing file -> nullptr + error message");
        FlamKitLoader loader;
        auto kit = loader.loadKit(juce::File("/nonexistent/path/to/kit.yaml"));
        expect(kit == nullptr, "Should fail for non-existent file");
        expect(!loader.getLastError().isEmpty(), "Should set error message");
    }

    void testUnsupportedExtension()
    {
        beginTest("Unsupported extension -> nullptr + error");
        YamlFixture f(makeKitYaml());
        juce::File badFile = f.get().getSiblingFile("kit.xml");
        f.get().copyFileTo(badFile);

        FlamKitLoader loader;
        auto kit = loader.loadKit(badFile);
        expect(kit == nullptr);
        expect(loader.getLastError().contains("Unsupported"));
        badFile.deleteFile();
    }

    void testEmptyFile()
    {
        beginTest("Empty file -> nullptr");
        juce::TemporaryFile tmp(".yaml");
        tmp.getFile().replaceWithText("");
        FlamKitLoader loader;
        auto kit = loader.loadKit(tmp.getFile());
        expect(kit == nullptr);
    }

    void testMalformedYaml()
    {
        beginTest("Malformed YAML -> nullptr");
        juce::TemporaryFile tmp(".yaml");
        // YAML that triggers a parse exception (unbalanced brackets / invalid flow)
        tmp.getFile().replaceWithText("name: [unclosed\npieces: }{invalid");
        FlamKitLoader loader;
        auto kit = loader.loadKit(tmp.getFile());
        expect(kit == nullptr, "Should reject malformed YAML");
    }

    void testMissingNameFails()
    {
        beginTest("Kit without name -> validateKit fails");
        juce::TemporaryFile tmp(".yaml");
        tmp.getFile().replaceWithText(
            "name: \"\"\n"
            "author: \"A\"\n"
            "version: \"1\"\n"
            "description: \"\"\n"
            "pieces:\n"
            "  - name: \"Kick\"\n"
            "    midiNote: 36\n"
            "    articulations:\n"
            "      - name: \"A\"\n"
            "        chokeGroup: -1\n"
            "        layers:\n"
            "          - velocityMin: 0.0\n"
            "            velocityMax: 1.0\n"
            "            gain: 1.0\n"
            "            roundRobinGroup: 0\n"
        );
        FlamKitLoader loader;
        auto kit = loader.loadKit(tmp.getFile());
        expect(kit == nullptr, "Empty name should fail validation");
    }

    void testNoPiecesFails()
    {
        beginTest("Kit with no pieces -> validateKit fails");
        juce::TemporaryFile tmp(".yaml");
        tmp.getFile().replaceWithText(
            "name: \"Kit\"\n"
            "author: \"A\"\n"
            "version: \"1\"\n"
            "description: \"\"\n"
            "pieces: []\n"
        );
        FlamKitLoader loader;
        auto kit = loader.loadKit(tmp.getFile());
        expect(kit == nullptr, "No pieces should fail validation");
    }

    void testEmptyArticulationFails()
    {
        beginTest("Articulation with no layers -> validateKit fails");
        juce::TemporaryFile tmp(".yaml");
        tmp.getFile().replaceWithText(
            "name: \"Kit\"\n"
            "author: \"A\"\n"
            "version: \"1\"\n"
            "description: \"\"\n"
            "pieces:\n"
            "  - name: \"Kick\"\n"
            "    midiNote: 36\n"
            "    articulations:\n"
            "      - name: \"A\"\n"
            "        chokeGroup: -1\n"
            "        layers: []\n"
        );
        FlamKitLoader loader;
        auto kit = loader.loadKit(tmp.getFile());
        expect(kit == nullptr, "Empty layers should fail validation");
    }

    // -------------------------------------------------------------------------
    // Successful parsing tests
    // -------------------------------------------------------------------------

    void testValidMinimalKit()
    {
        beginTest("Valid YAML kit parses successfully");
        YamlFixture f(makeKitYaml());
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr, "Minimal valid kit should parse");
        if (!kit) return;

        expectEquals(kit->name, juce::String("Test Kit"));
        expectEquals(kit->author, juce::String("Test Author"));
        expectEquals(kit->version, juce::String("1.0"));
        expectEquals(kit->getDrumPieceCount(), 1);
        expectEquals(kit->getTotalSampleCount(), 1);
    }

    void testMidiNoteMapping()
    {
        beginTest("MIDI note parsed correctly");
        YamlFixture f(makeKitYaml("Kit", "A", 42));
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;
        expectEquals(kit->pieces[0].midiNote, 42);
    }

    void testVelocityRanges()
    {
        beginTest("Velocity ranges parsed: 3 layers cover [0,1]");
        YamlFixture f(makeKitYaml("Kit", "A", 36, -1, 3));
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;

        const auto& layers = kit->pieces[0].articulations[0].layers;
        expectEquals((int)layers.size(), 3);

        expectWithinAbsoluteError(layers.front().velocityMin, 0.0f, 0.001f);
        expectWithinAbsoluteError(layers.back().velocityMax,  1.0f, 0.001f);

        for (size_t i = 1; i < layers.size(); ++i)
            expectWithinAbsoluteError(layers[i].velocityMin,
                                      layers[i - 1].velocityMax, 0.001f);
    }

    void testChokeGroupParsed()
    {
        beginTest("chokeGroup field parsed correctly");
        YamlFixture f(makeKitYaml("Kit", "A", 36, 0));
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;
        expectEquals(kit->pieces[0].articulations[0].chokeGroup, 0);
    }

    void testRoundRobinGroups()
    {
        beginTest("Round-robin group indices parsed per layer");
        YamlFixture f(makeKitYaml("Kit", "A", 36, -1, 3));
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;

        const auto& layers = kit->pieces[0].articulations[0].layers;
        for (int i = 0; i < (int)layers.size(); ++i)
            expectEquals(layers[i].roundRobinGroup, i + 1,
                         "Layer " + juce::String(i) + " roundRobinGroup");
    }

    void testChannelNamesDetection()
    {
        beginTest("Channel names parsed from YAML channels array");
        YamlFixture f(makeKitYaml("Kit", "A", 36, -1, 1, 3));
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;

        expectEquals((int)kit->channelNames.size(), 3);
        expectEquals(kit->channelNames[0], juce::String("Ch1"));
        expectEquals(kit->channelNames[1], juce::String("Ch2"));
        expectEquals(kit->channelNames[2], juce::String("Ch3"));
    }

    void testKitSettings()
    {
        beginTest("GlobalSettings parsed correctly");
        YamlFixture f(makeKitYaml());
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr);
        if (!kit) return;
        expectWithinAbsoluteError(kit->settings.masterGain, 1.0f, 0.001f);
        expectEquals(kit->settings.maxPolyphony, 64);
        expect(kit->settings.useRoundRobin);
    }

    // -------------------------------------------------------------------------
    // formatVersion
    // -------------------------------------------------------------------------

    void testFormatVersionAbsentMeansOne()
    {
        beginTest("formatVersion absent -> legacy version 1");
        YamlFixture f(makeKitYaml());
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr, loader.getLastError());
        if (!kit) return;
        expectEquals(kit->formatVersion, 1);
    }

    void testFormatVersionOneLoads()
    {
        beginTest("formatVersion: 1 loads");
        YamlFixture f("formatVersion: 1\n" + makeKitYaml());
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit != nullptr, loader.getLastError());
        if (!kit) return;
        expectEquals(kit->formatVersion, 1);
        expectEquals(FLAMKIT_FORMAT_VERSION, 1);
    }

    void testFormatVersionTooNewFails()
    {
        beginTest("formatVersion newer than supported -> clear error naming both versions");
        const int newer = FLAMKIT_FORMAT_VERSION + 1;
        // The body after the version is deliberately not v1 schema: the loader must
        // stop at the version check instead of misreading it.
        YamlFixture f("formatVersion: " + juce::String(newer) + "\n"
                      "name: \"Future Kit\"\n"
                      "pieces: \"something only version " + juce::String(newer) + " understands\"\n");
        FlamKitLoader loader;
        auto kit = loader.loadKit(f.get());
        expect(kit == nullptr, "A kit newer than the loader must not load");

        const auto error = loader.getLastError();
        expect(error.contains("version " + juce::String(newer)), "Error names the kit's version: " + error);
        expect(error.contains("version " + juce::String(FLAMKIT_FORMAT_VERSION)), "Error names the supported version: " + error);
        expect(error.contains("Update FlamKit"), "Error tells the user what to do: " + error);
    }

    void testFormatVersionMalformedFails()
    {
        beginTest("formatVersion that is not a whole number >= 1 -> error");
        const char* badValues[] = { "0", "-1", "1.5", "\"one\"", "true", "[1]", "{v: 1}", "~", "" };
        for (const auto* bad : badValues)
        {
            YamlFixture f("formatVersion: " + juce::String(bad) + "\n" + makeKitYaml());
            FlamKitLoader loader;
            auto kit = loader.loadKit(f.get());
            expect(kit == nullptr, "formatVersion: " + juce::String(bad) + " should be rejected");
            expect(loader.getLastError().contains("invalid formatVersion"),
                   "formatVersion: " + juce::String(bad) + " error: " + loader.getLastError());
        }
    }

    // -------------------------------------------------------------------------
    // Serializer round trip
    // -------------------------------------------------------------------------

    void testSaveRoundTripPreservesEveryField()
    {
        beginTest("saveKit -> loadKit preserves every persisted field");

        auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                       .getNonexistentChildFile("flamkit_roundtrip", "", false);
        dir.createDirectory();
        const auto kitFile = dir.getChildFile("flamkit.yaml");

        DrumKit kit;
        kit.name = "Round \"Trip\" Kit";
        kit.author = "A. Uthor \\ Co";
        kit.version = "2.3.1";
        kit.description = "Line one\nLine two:\ttabbed";
        kit.coverImageFile = dir.getChildFile("Art/cover.png");
        kit.tags = { "acoustic", "multi-mic" };
        kit.channelNames = { "Kick In", "OH-L", "OH-R" };
        kit.settings.masterGain = 0.8f;
        kit.settings.maxPolyphony = 96;
        kit.settings.useRoundRobin = false;
        kit.settings.defaultHumanization = 0.25f;

        DrumPiece piece;
        piece.name = "Hi-Hat Closed";
        piece.midiNote = 42;
        Articulation art;
        art.name = "Tip";
        art.chokeGroup = 3;
        art.attackTime = 0.002f;
        art.holdTime = 0.01f;
        art.decayTime = 0.3f;
        art.sustainLevel = 0.9f;
        art.releaseTime = 0.123456789f;
        for (int i = 0; i < 3; ++i)
        {
            SampleLayer layer;
            layer.sampleFile = dir.getChildFile("Samples/Hat/hat_" + juce::String(i) + ".wav");
            layer.velocityMin = static_cast<float>(i) / 3.0f;   // not exactly representable in 6 digits
            layer.velocityMax = static_cast<float>(i + 1) / 3.0f;
            layer.gain = 0.7f + 0.1f * static_cast<float>(i);
            layer.roundRobinGroup = i;
            art.layers.push_back(layer);
        }
        piece.articulations.push_back(art);
        kit.pieces.push_back(piece);

        FlamKitLoader loader;
        expect(loader.saveKit(kit, kitFile), "saveKit failed: " + loader.getLastError());
        expect(loader.getNonPortablePaths().isEmpty(), "Files inside the kit folder are portable");
        expect(kitFile.loadFileAsString().startsWith("formatVersion: " + juce::String(FLAMKIT_FORMAT_VERSION) + "\n"),
               "formatVersion is the first line");

        auto loaded = loader.loadKit(kitFile);
        expect(loaded != nullptr, "reload failed: " + loader.getLastError());
        if (loaded)
        {
            expectEquals(loaded->formatVersion, FLAMKIT_FORMAT_VERSION);
            expectEquals(loaded->name, kit.name);
            expectEquals(loaded->author, kit.author);
            expectEquals(loaded->version, kit.version);
            expectEquals(loaded->description, kit.description);
            expect(loaded->coverImageFile == kit.coverImageFile, loaded->coverImageFile.getFullPathName());
            expect(loaded->tags == kit.tags, "tags");
            expect(loaded->channelNames == kit.channelNames, "channel names");
            expect(loaded->settings.masterGain == kit.settings.masterGain, "masterGain");
            expectEquals(loaded->settings.maxPolyphony, kit.settings.maxPolyphony);
            expect(loaded->settings.useRoundRobin == kit.settings.useRoundRobin, "useRoundRobin");
            expect(loaded->settings.defaultHumanization == kit.settings.defaultHumanization, "defaultHumanization");

            expectEquals((int) loaded->pieces.size(), 1);
            const auto& p = loaded->pieces[0];
            expectEquals(p.name, piece.name);
            expectEquals(p.midiNote, piece.midiNote);
            expectEquals((int) p.articulations.size(), 1);
            const auto& a = p.articulations[0];
            expectEquals(a.name, art.name);
            expectEquals(a.chokeGroup, art.chokeGroup);
            // Exact float equality: the serializer must not round values.
            expect(a.attackTime == art.attackTime, "attackTime");
            expect(a.holdTime == art.holdTime, "holdTime");
            expect(a.decayTime == art.decayTime, "decayTime");
            expect(a.sustainLevel == art.sustainLevel, "sustainLevel");
            expect(a.releaseTime == art.releaseTime, "releaseTime");
            expectEquals((int) a.layers.size(), (int) art.layers.size());
            for (size_t i = 0; i < a.layers.size() && i < art.layers.size(); ++i)
            {
                const auto& got = a.layers[i];
                const auto& want = art.layers[i];
                expect(got.sampleFile == want.sampleFile, got.sampleFile.getFullPathName());
                expect(got.velocityMin == want.velocityMin, "velocityMin " + juce::String(got.velocityMin, 9));
                expect(got.velocityMax == want.velocityMax, "velocityMax " + juce::String(got.velocityMax, 9));
                expect(got.gain == want.gain, "gain");
                expectEquals(got.roundRobinGroup, want.roundRobinGroup);
            }
        }

        dir.deleteRecursively();
    }

    void testNonFiniteValuesFailToLoad()
    {
        beginTest("NaN / infinite numbers -> nullptr + error naming the key and line");

        // yaml-cpp itself accepts these spellings as floats.
        struct Case { const char* find; const char* replace; const char* key; int line; };
        const Case cases[] = {
            { "            gain: 1.0", "            gain: .nan", "gain", 19 },
            { "            gain: 1.0", "            gain: -.Inf", "gain", 19 },
            { "            velocityMax: 1.0000", "            velocityMax: .inf", "velocityMax", 18 },
            { "  masterGain: 1.0", "  masterGain: .NaN", "masterGain", 6 },
            { "        chokeGroup: -1\n", "        chokeGroup: -1\n        attackTime: +.inf\n", "attackTime", 16 },
        };

        for (const auto& c : cases)
        {
            const auto base = makeKitYaml();
            expect(base.contains(c.find), juce::String("fixture lacks ") + c.find);
            YamlFixture f(base.replace(c.find, c.replace));

            FlamKitLoader loader;
            auto kit = loader.loadKit(f.get());
            const auto error = loader.getLastError();
            expect(kit == nullptr, juce::String(c.replace) + " should not load");
            expect(error.contains(juce::String(c.key) + " is "), error);
            expect(error.contains("must be a finite number"), error);
            expect(error.contains("line " + juce::String(c.line) + ":"), error);
        }
    }

    void testNonFiniteValuesRefuseToSave()
    {
        beginTest("saveKit refuses NaN / infinite numbers, naming the field, and writes nothing");

        const auto makeKit = []
        {
            DrumKit kit;
            kit.name = "Kit";
            DrumPiece piece;
            piece.name = "Snare";
            Articulation art;
            art.name = "Center";
            art.layers.resize(2);
            piece.articulations.push_back(art);
            kit.pieces.push_back(piece);
            return kit;
        };

        auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                       .getNonexistentChildFile("flamkit_nonfinite", "", false);
        dir.createDirectory();
        const auto kitFile = dir.getChildFile("flamkit.yaml");

        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();

        struct Case { std::function<void (DrumKit&)> spoil; juce::String field; };
        const std::vector<Case> cases {
            { [&] (DrumKit& k) { k.pieces[0].articulations[0].layers[1].gain = nan; },
              "pieces[0].articulations[0].layers[1].gain (piece \"Snare\")" },
            { [&] (DrumKit& k) { k.pieces[0].articulations[0].attackTime = inf; },
              "pieces[0].articulations[0].attackTime (piece \"Snare\")" },
            { [&] (DrumKit& k) { k.pieces[0].articulations[0].layers[0].velocityMin = -inf; },
              "pieces[0].articulations[0].layers[0].velocityMin (piece \"Snare\")" },
            { [&] (DrumKit& k) { k.settings.masterGain = nan; }, "settings.masterGain" },
        };

        for (const auto& c : cases)
        {
            auto kit = makeKit();
            c.spoil(kit);

            FlamKitLoader loader;
            expect(!loader.saveKit(kit, kitFile), "saved a kit with a non-finite " + c.field);
            expect(loader.getLastError().contains(c.field + " is not a finite number"), loader.getLastError());
            expect(!kitFile.exists(), "nothing may be written");
        }

        // The same kit with finite values saves and reloads.
        FlamKitLoader loader;
        expect(loader.saveKit(makeKit(), kitFile), loader.getLastError());
        expect(loader.loadKit(kitFile) != nullptr, loader.getLastError());

        dir.deleteRecursively();
    }

    void testControlCharactersRoundTrip()
    {
        beginTest("Control and other non-printable characters in strings are escaped and round-trip");

        // Every C0 control, DEL, the C1 range (NEL is a YAML line break), the Unicode line and
        // paragraph separators and BOM, plus printable non-ASCII that must stay as it is.
        juce::String awkward("a");
        for (juce::juce_wchar c = 1; c < 0x20; ++c)
            awkward << c;
        for (juce::juce_wchar c : { 0x7f, 0x80, 0x85, 0x9f, 0x2028, 0x2029, 0xfeff, 0xe9, 0x2713, 0x1d11e })
            awkward << c;
        awkward << "\"\\z";

        auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                       .getNonexistentChildFile("flamkit_control_chars", "", false);
        dir.createDirectory();
        const auto kitFile = dir.getChildFile("flamkit.yaml");

        DrumKit kit;
        kit.name = "Kit " + awkward;
        kit.description = awkward;
        kit.tags = { awkward };
        kit.channelNames = { awkward };
        DrumPiece piece;
        piece.name = awkward;
        Articulation art;
        art.name = awkward;
        art.layers.resize(1);
        piece.articulations.push_back(art);
        kit.pieces.push_back(piece);

        FlamKitLoader loader;
        expect(loader.saveKit(kit, kitFile), loader.getLastError());

        // Nothing but printable text and the '\n' line ends may appear raw in the file.
        const auto text = kitFile.loadFileAsString();
        int rawControls = 0;
        for (auto p = text.getCharPointer(); !p.isEmpty();)
        {
            const auto c = p.getAndAdvance();
            if (c != '\n' && (c < 0x20 || c == 0x7f || (c >= 0x80 && c <= 0x9f)
                              || c == 0x2028 || c == 0x2029 || c == 0xfeff))
                ++rawControls;
        }
        expectEquals(rawControls, 0);
        expect(text.contains("\\u0001") && text.contains("\\u0085") && text.contains("\\u2028"), text);
        expect(text.containsChar((juce::juce_wchar) 0x2713), "printable non-ASCII stays raw");

        auto loaded = loader.loadKit(kitFile);
        expect(loaded != nullptr, "reload failed: " + loader.getLastError());
        if (loaded)
        {
            expect(loaded->name == kit.name, "name");
            expect(loaded->description == awkward, "description");
            expect(loaded->tags == kit.tags, "tags");
            expect(loaded->channelNames == kit.channelNames, "channel names");
            expect(loaded->pieces[0].name == awkward, "piece name");
            expect(loaded->pieces[0].articulations[0].name == awkward, "articulation name");
        }

        dir.deleteRecursively();
    }
};

static FlamKitLoaderTest flamKitLoaderTest;

} // namespace flam
