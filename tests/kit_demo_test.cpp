// kit_demo_test.cpp
// flam-demo's pattern generator: role mapping, sequence generation and kit lint.
// Pure logic on in-memory DrumKit structs — no samples, no engine, no audio device.

#include <catch2/catch_test_macros.hpp>

#include "Demo/KitDemo.h"
#include "Formats/FlamKitLoader.h"

#include <set>

using flam::demo::Role;

namespace {

using VelocityRange = std::pair<float, float>;

flam::DrumPiece makePiece(const char* name, int note, int chokeGroup = -1,
                          const std::vector<VelocityRange>& layers = { { 0.0f, 1.0f } })
{
    flam::Articulation articulation;
    articulation.name = "Hit";
    articulation.chokeGroup = chokeGroup;
    for (const auto& range : layers)
    {
        flam::SampleLayer layer;
        layer.velocityMin = range.first;
        layer.velocityMax = range.second;
        articulation.layers.push_back(layer);
    }

    flam::DrumPiece piece;
    piece.name = name;
    piece.midiNote = note;
    piece.articulations.push_back(articulation);
    return piece;
}

// A rock kit with alternates, laid out like the bundled DrumGizmo conversions.
flam::DrumKit makeFullKit()
{
    flam::DrumKit kit;
    kit.name = "Test Kit";
    kit.pieces = {
        makePiece("Kick 2", 35),
        makePiece("Kick", 36),
        makePiece("Snare Rim", 37),
        makePiece("Snare", 38),
        makePiece("Snare Rest", 40),
        makePiece("Tom3", 41),
        makePiece("Hi-Hat Closed", 42, 0),
        makePiece("Tom2", 43),
        makePiece("Hi-Hat Foot", 44, 0),
        makePiece("Hi-Hat Semi Open", 46, 0),
        makePiece("Tom1", 47),
        makePiece("Crash Left", 49),
        makePiece("Ride Tip", 51),
        makePiece("China Cymbal", 52),
        makePiece("Ride Shank Bell", 53),
        makePiece("Crash Right", 57),
        makePiece("Hi-Hat Open", 58, 0),
    };
    return kit;
}

Role roleOf(const flam::demo::RoleMap& roles, int note)
{
    const auto* piece = roles.find(note);
    REQUIRE(piece != nullptr);
    return piece->role;
}

} // namespace

TEST_CASE("Pieces are classified into roles by name", "[demo][roles]")
{
    const auto kit = makeFullKit();
    const flam::demo::RoleMap roles(kit);

    CHECK(roleOf(roles, 36) == Role::Kick);
    CHECK(roleOf(roles, 35) == Role::Kick);
    CHECK(roleOf(roles, 37) == Role::SideStick);
    CHECK(roleOf(roles, 38) == Role::Snare);
    CHECK(roleOf(roles, 40) == Role::Other);       // "rest" articulations are not playable voices
    CHECK(roleOf(roles, 42) == Role::HatClosed);
    CHECK(roleOf(roles, 44) == Role::HatPedal);
    CHECK(roleOf(roles, 46) == Role::HatOpen);
    CHECK(roleOf(roles, 58) == Role::HatOpen);
    CHECK(roleOf(roles, 47) == Role::Tom);
    CHECK(roleOf(roles, 49) == Role::Crash);
    CHECK(roleOf(roles, 52) == Role::China);
    CHECK(roleOf(roles, 51) == Role::Ride);
    CHECK(roleOf(roles, 53) == Role::RideBell);
}

TEST_CASE("Role primaries prefer the canonical piece; variants cycle alternates", "[demo][roles]")
{
    const auto kit = makeFullKit();
    const flam::demo::RoleMap roles(kit);

    CHECK(roles.note(Role::Kick) == 36);          // GM kick beats "Kick 2" on 35, despite file order
    CHECK(roles.note(Role::Kick, 1) == 35);
    CHECK(roles.note(Role::Kick, 2) == 36);       // wraps
    CHECK(roles.note(Role::HatOpen) == 58);       // fully open beats semi-open, even off the GM note
    CHECK(roles.note(Role::Crash, 1) == 57);
}

TEST_CASE("Toms are ordered high to low and spread across requested positions", "[demo][roles]")
{
    const auto kit = makeFullKit();
    const flam::demo::RoleMap roles(kit);

    CHECK(roles.tom(0, 3) == 47);
    CHECK(roles.tom(1, 3) == 43);
    CHECK(roles.tom(2, 3) == 41);
    CHECK(roles.tom(0, 2) == 47);
    CHECK(roles.tom(1, 2) == 41);
}

TEST_CASE("Names that merely contain a drum word are not misclassified", "[demo][roles]")
{
    flam::DrumKit kit;
    kit.name = "Tricky";
    kit.pieces = { makePiece("Snare Bottom", 38), makePiece("Perc A", 36), makePiece("Cowbell", 56) };
    const flam::demo::RoleMap roles(kit);

    CHECK(roleOf(roles, 38) == Role::Snare);   // "Bottom" contains "tom"
    CHECK(roleOf(roles, 36) == Role::Kick);    // unhelpful name: falls back to the GM note
    CHECK(roleOf(roles, 56) == Role::Other);
}

TEST_CASE("Missing roles fall back to a related piece, or -1 when nothing fits", "[demo][roles]")
{
    flam::DrumKit kit;
    kit.name = "Sparse";
    kit.pieces = { makePiece("Kick", 36), makePiece("Hi-Hat Closed", 42) };
    const flam::demo::RoleMap roles(kit);

    CHECK(roles.note(Role::HatOpen) == 42);
    CHECK(roles.note(Role::Ride) == 42);
    CHECK(roles.note(Role::Snare) == -1);
    CHECK(roles.tom(0, 3) == -1);
}

TEST_CASE("Layer analysis finds one velocity per layer and counts round-robins", "[demo][layers]")
{
    flam::DrumKit kit;
    kit.name = "Layers";
    kit.pieces = { makePiece("Snare", 38, -1, { { 0.0f, 0.33f }, { 0.34f, 0.66f },
                                                { 0.67f, 1.0f }, { 0.67f, 1.0f }, { 0.67f, 1.0f } }) };
    const flam::demo::RoleMap roles(kit);
    const auto& snare = roles.all().front();

    REQUIRE(snare.layerVelocities.size() == 3);
    CHECK(snare.layerVelocities[0] <= 41);                      // 0.33 * 127
    CHECK((snare.layerVelocities[1] >= 44 && snare.layerVelocities[1] <= 83));
    CHECK(snare.layerVelocities[2] >= 86);
    CHECK(snare.maxRoundRobins() == 3);
    CHECK(snare.layersAtVelocity[20] == 1);
    CHECK(snare.layersAtVelocity[120] == 3);
}

TEST_CASE("The default demo plays every reachable piece of the kit", "[demo][sequence]")
{
    const auto kit = makeFullKit();
    const auto sequence = flam::demo::buildSequence(kit, {});

    std::set<int> played;
    for (const auto& event : sequence.events)
        played.insert(event.note);

    for (const auto& piece : kit.pieces)
        CHECK(played.count(piece.midiNote) == 1);

    // ...and nothing the kit doesn't have.
    CHECK(played.size() == kit.pieces.size());
}

TEST_CASE("Generated sequences are well-formed", "[demo][sequence]")
{
    const auto kit = makeFullKit();
    flam::demo::Options options;
    options.scenes = { "tour", "layers", "roundrobin", "accents", "chokes", "grooves", "tempo", "stress" };
    const auto sequence = flam::demo::buildSequence(kit, options);

    REQUIRE(sequence.scenes.size() == 8);
    REQUIRE_FALSE(sequence.events.empty());

    double previous = 0.0;
    for (const auto& event : sequence.events)
    {
        REQUIRE(event.timeMs >= previous);
        REQUIRE(event.timeMs <= sequence.lengthMs);
        REQUIRE((event.velocity >= 1 && event.velocity <= 127));
        previous = event.timeMs;
    }

    // Scenes tile the timeline with no gaps or overlaps.
    for (size_t i = 0; i < sequence.scenes.size(); ++i)
    {
        CHECK(sequence.scenes[i].endMs > sequence.scenes[i].startMs);
        if (i > 0)
            CHECK(juce::exactlyEqual(sequence.scenes[i].startMs, sequence.scenes[i - 1].endMs));
    }
    CHECK(juce::exactlyEqual(sequence.scenes.back().endMs, sequence.lengthMs));
}

TEST_CASE("Sequence generation is deterministic", "[demo][sequence][determinism]")
{
    const auto kit = makeFullKit();
    const auto a = flam::demo::buildSequence(kit, {});
    const auto b = flam::demo::buildSequence(kit, {});

    REQUIRE(a.events.size() == b.events.size());
    for (size_t i = 0; i < a.events.size(); ++i)
    {
        REQUIRE(juce::exactlyEqual(a.events[i].timeMs, b.events[i].timeMs));
        REQUIRE(a.events[i].note == b.events[i].note);
        REQUIRE(a.events[i].velocity == b.events[i].velocity);
    }
}

TEST_CASE("Scene selection and base tempo are honoured", "[demo][sequence]")
{
    const auto kit = makeFullKit();

    flam::demo::Options slow, fast;
    slow.scenes = fast.scenes = { "grooves", "not-a-scene" };
    slow.bpm = 80.0;
    fast.bpm = 160.0;

    const auto slowSequence = flam::demo::buildSequence(kit, slow);
    const auto fastSequence = flam::demo::buildSequence(kit, fast);

    REQUIRE(slowSequence.scenes.size() == 1);
    CHECK(slowSequence.scenes.front().id == "grooves");
    CHECK(slowSequence.events.size() == fastSequence.events.size());
    CHECK(slowSequence.lengthMs > fastSequence.lengthMs * 1.5);
}

TEST_CASE("A one-piece kit still produces a playable demo", "[demo][sequence]")
{
    flam::DrumKit kit;
    kit.name = "Kick Only";
    kit.pieces = { makePiece("Test Kick", 36) };

    const auto sequence = flam::demo::buildSequence(kit, {});
    REQUIRE_FALSE(sequence.events.empty());
    for (const auto& event : sequence.events)
        REQUIRE(event.note == 36);
}

TEST_CASE("Lint reports kit-definition problems", "[demo][lint]")
{
    flam::DrumKit kit;
    kit.name = "Broken";
    kit.pieces = {
        makePiece("Kick", 36, -1, { { 0.2f, 1.0f } }),       // nothing below velocity 26
        makePiece("Kick Duplicate", 36),                      // unreachable
        makePiece("Hi-Hat Closed", 42, 0),
        makePiece("Hi-Hat Open", 46, -1),                     // can't be choked
    };
    kit.pieces[0].articulations[0].layers[0].sampleFile = juce::File::getSpecialLocation(juce::File::tempDirectory)
                                                               .getChildFile("flam-demo-test-missing-sample.wav");

    const auto issues = flam::demo::lintKit(kit);
    auto mentions = [&](const char* text, flam::demo::LintIssue::Severity severity)
    {
        for (const auto& issue : issues)
            if (issue.severity == severity && issue.message.contains(text))
                return true;
        return false;
    };

    using Severity = flam::demo::LintIssue::Severity;
    CHECK(mentions("sample files missing", Severity::Error));
    CHECK(mentions("shares MIDI note 36", Severity::Warning));
    CHECK(mentions("no layer for velocities 1-25", Severity::Warning));
    CHECK(mentions("shares no choke group", Severity::Warning));
    CHECK(mentions("'Snare'", Severity::Info));
}

TEST_CASE("Lint flags envelopes that fade the recording", "[demo][lint]")
{
    flam::DrumKit kit;
    kit.name = "Faded";
    kit.pieces = { makePiece("Kick", 36), makePiece("Crash", 49), makePiece("Tom", 45) };

    // Kick keeps the loader's neutral default (sustain 1.0).
    kit.pieces[1].articulations[0].decayTime = 2.0f;
    kit.pieces[1].articulations[0].sustainLevel = 0.2f;
    kit.pieces[2].articulations[0].decayTime = 0.5f;
    kit.pieces[2].articulations[0].sustainLevel = 0.0f;

    int fadeWarnings = 0;
    bool crashFlagged = false, tomFlagged = false;
    for (const auto& issue : flam::demo::lintKit(kit))
    {
        if (! issue.message.contains("envelope fades each hit"))
            continue;
        ++fadeWarnings;
        CHECK(issue.severity == flam::demo::LintIssue::Severity::Warning);
        crashFlagged = crashFlagged || issue.message.contains("'Crash' envelope fades each hit to 20% (-14.0 dB) over 2.00 s");
        tomFlagged   = tomFlagged   || issue.message.contains("'Tom' envelope fades each hit to silence over 0.50 s");
    }

    CHECK(fadeWarnings == 2);
    CHECK(crashFlagged);
    CHECK(tomFlagged);
}
