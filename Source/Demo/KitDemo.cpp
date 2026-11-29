// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "KitDemo.h"
#include "../Formats/FlamKitLoader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>

namespace flam::demo {

// ===========================================================================
// Role classification
// ===========================================================================

const char* roleName(Role role) noexcept
{
    switch (role)
    {
        case Role::Kick:      return "Kick";
        case Role::Snare:     return "Snare";
        case Role::SideStick: return "Side stick";
        case Role::HatClosed: return "Hat closed";
        case Role::HatPedal:  return "Hat pedal";
        case Role::HatOpen:   return "Hat open";
        case Role::Tom:       return "Tom";
        case Role::Crash:     return "Crash";
        case Role::China:     return "China";
        case Role::Ride:      return "Ride";
        case Role::RideBell:  return "Ride bell";
        case Role::Other:     return "Other";
    }
    return "Other";
}

int MappedPiece::maxRoundRobins() const noexcept
{
    return *std::max_element(layersAtVelocity.begin() + 1, layersAtVelocity.end());
}

namespace {

bool hasAny(const juce::String& text, std::initializer_list<const char*> needles)
{
    for (const auto* needle : needles)
        if (text.contains(needle))
            return true;
    return false;
}

Role roleFromGmNote(int note)
{
    switch (note)
    {
        case 35: case 36:                               return Role::Kick;
        case 37:                                        return Role::SideStick;
        case 38: case 40:                               return Role::Snare;
        case 41: case 43: case 45: case 47: case 48: case 50: return Role::Tom;
        case 42:                                        return Role::HatClosed;
        case 44:                                        return Role::HatPedal;
        case 46:                                        return Role::HatOpen;
        case 49: case 55: case 57:                      return Role::Crash;
        case 52:                                        return Role::China;
        case 51: case 59:                               return Role::Ride;
        case 53:                                        return Role::RideBell;
        default:                                        return Role::Other;
    }
}

// Names win over note numbers: kits routinely park extra articulations on spare notes
// (e.g. a second closed hi-hat on 56, GM's cowbell).
Role classify(const DrumPiece& piece)
{
    const auto name = piece.name.toLowerCase();

    // "Rest" articulations (stick resting on the head) are effects, not playable voices.
    if (name.contains("rest"))
        return Role::Other;

    if (hasAny(name, { "hat", "hh" }))
    {
        if (hasAny(name, { "foot", "pedal", "chick" })) return Role::HatPedal;
        if (hasAny(name, { "open", "loose" }))          return Role::HatOpen;
        return Role::HatClosed;
    }

    if (hasAny(name, { "kick", "kdrum", "bass drum", "bassdrum" }))
        return Role::Kick;

    // Checked before "tom": "Snare Bottom" contains "tom".
    if (name.contains("snare"))
        return (hasAny(name, { "side", "stick", "cross", "rim" }) && ! name.contains("rimshot"))
                   ? Role::SideStick : Role::Snare;

    if (hasAny(name, { "side stick", "sidestick", "cross stick", "rim click" }))
        return Role::SideStick;

    if (name.contains("tom"))    return Role::Tom;
    if (name.contains("china"))  return Role::China;
    if (hasAny(name, { "crash", "splash" })) return Role::Crash;
    if (name.contains("ride"))   return name.contains("bell") ? Role::RideBell : Role::Ride;

    return roleFromGmNote(piece.midiNote);
}

int canonicalNote(Role role)
{
    switch (role)
    {
        case Role::Kick:      return 36;
        case Role::Snare:     return 38;
        case Role::SideStick: return 37;
        case Role::HatClosed: return 42;
        case Role::HatPedal:  return 44;
        case Role::HatOpen:   return 46;
        case Role::Crash:     return 49;
        case Role::China:     return 52;
        case Role::Ride:      return 51;
        case Role::RideBell:  return 53;
        case Role::Tom:
        case Role::Other:     break;
    }
    return -1;
}

// Lower = better primary for its role.
int primaryRank(const MappedPiece& piece)
{
    const auto name = piece.name.toLowerCase();
    return (hasAny(name, { "semi", "half" }) ? 2 : 0)
         + (piece.midiNote == canonicalNote(piece.role) ? 0 : 1);
}

bool isCymbal(Role role)
{
    return role == Role::Crash || role == Role::China || role == Role::Ride
        || role == Role::RideBell || role == Role::HatOpen;
}

// Mirrors VoiceManager::findBestLayer's match test exactly (float compare on v/127).
bool layerCovers(const SampleLayer& layer, int midiVelocity)
{
    const float velocity = static_cast<float>(midiVelocity) / 127.0f;
    return velocity >= layer.velocityMin && velocity <= layer.velocityMax;
}

void analyseLayers(const DrumPiece& piece, MappedPiece& out)
{
    if (piece.articulations.empty())
        return;

    // The engine currently plays only the first articulation.
    const auto& layers = piece.articulations.front().layers;

    for (int v = 1; v <= 127; ++v)
        for (const auto& layer : layers)
            if (layerCovers(layer, v))
                ++out.layersAtVelocity[static_cast<size_t>(v)];

    // Distinct velocity ranges = distinct layers (round-robins share a range).
    std::vector<std::pair<float, float>> ranges;
    for (const auto& layer : layers)
    {
        const bool known = std::any_of(ranges.begin(), ranges.end(), [&](const auto& r)
        {
            return std::abs(r.first - layer.velocityMin) < 1.0e-4f
                && std::abs(r.second - layer.velocityMax) < 1.0e-4f;
        });
        if (! known)
            ranges.emplace_back(layer.velocityMin, layer.velocityMax);
    }

    for (const auto& range : ranges)
    {
        SampleLayer probe;
        probe.velocityMin = range.first;
        probe.velocityMax = range.second;

        std::vector<int> covered;
        for (int v = 1; v <= 127; ++v)
            if (layerCovers(probe, v))
                covered.push_back(v);

        if (! covered.empty())
            out.layerVelocities.push_back(covered[covered.size() / 2]);
    }

    std::sort(out.layerVelocities.begin(), out.layerVelocities.end());
    out.layerVelocities.erase(std::unique(out.layerVelocities.begin(), out.layerVelocities.end()),
                              out.layerVelocities.end());
}

} // namespace

RoleMap::RoleMap(const DrumKit& kit)
{
    std::array<bool, 128> noteTaken{};

    for (const auto& piece : kit.pieces)
    {
        if (piece.midiNote < 0 || piece.midiNote > 127)
            continue;

        // The engine resolves a note to the first piece that claims it; later ones are unreachable.
        auto& taken = noteTaken[static_cast<size_t>(piece.midiNote)];
        if (taken)
            continue;
        taken = true;

        MappedPiece mapped;
        mapped.name     = piece.name;
        mapped.midiNote = piece.midiNote;
        mapped.role     = classify(piece);
        if (! piece.articulations.empty())
            mapped.chokeGroup = piece.articulations.front().chokeGroup;
        analyseLayers(piece, mapped);
        pieces.push_back(std::move(mapped));
    }

    std::stable_sort(pieces.begin(), pieces.end(), [](const MappedPiece& a, const MappedPiece& b)
    {
        if (a.role != b.role)
            return static_cast<int>(a.role) < static_cast<int>(b.role);
        if (a.role == Role::Tom)
            return a.midiNote > b.midiNote;   // GM convention: higher note = higher tom
        return primaryRank(a) < primaryRank(b);
    });
}

std::vector<const MappedPiece*> RoleMap::in(Role role) const
{
    std::vector<const MappedPiece*> result;
    for (const auto& piece : pieces)
        if (piece.role == role)
            result.push_back(&piece);
    return result;
}

int RoleMap::note(Role role, int variant) const
{
    // Each role degrades to the nearest thing a drummer would reach for instead.
    static const std::array<std::vector<Role>, numRoles> fallbacks {{
        /* Kick      */ { Role::Kick },
        /* Snare     */ { Role::Snare, Role::SideStick },
        /* SideStick */ { Role::SideStick, Role::Snare },
        /* HatClosed */ { Role::HatClosed, Role::HatPedal, Role::Ride },
        /* HatPedal  */ { Role::HatPedal, Role::HatClosed },
        /* HatOpen   */ { Role::HatOpen, Role::HatClosed, Role::Crash },
        /* Tom       */ { Role::Tom, Role::Snare },
        /* Crash     */ { Role::Crash, Role::China, Role::Ride },
        /* China     */ { Role::China, Role::Crash },
        /* Ride      */ { Role::Ride, Role::HatClosed, Role::Crash },
        /* RideBell  */ { Role::RideBell, Role::Ride, Role::HatClosed },
        /* Other     */ { Role::Other },
    }};

    for (const auto candidate : fallbacks[static_cast<size_t>(role)])
    {
        const auto matches = in(candidate);
        if (! matches.empty())
        {
            const auto count = static_cast<int>(matches.size());
            return matches[static_cast<size_t>(((variant % count) + count) % count)]->midiNote;
        }
    }
    return -1;
}

int RoleMap::tom(int index, int of) const
{
    const auto toms = in(Role::Tom);
    if (toms.empty())
        return note(Role::Snare);

    const int last = static_cast<int>(toms.size()) - 1;
    const double position = of > 1 ? static_cast<double>(juce::jlimit(0, of - 1, index)) / (of - 1) : 0.0;
    return toms[static_cast<size_t>(juce::roundToInt(position * last))]->midiNote;
}

const MappedPiece* RoleMap::find(int midiNote) const
{
    for (const auto& piece : pieces)
        if (piece.midiNote == midiNote)
            return &piece;
    return nullptr;
}

// ===========================================================================
// Sequence builder
// ===========================================================================

namespace {

class Builder
{
public:
    /** One voice of a drum-tab bar. `steps` divides the bar evenly, one char per step:
     *    -  rest      g  ghost      s  soft      x  normal      X  accent      f  flam */
    struct Lane
    {
        int note;
        const char* steps;
    };

    Builder(const RoleMap& roleMap, Sequence& sequence, double baseTempo)
        : roles(roleMap), baseBpm(baseTempo), seq(sequence), tempo(baseTempo) {}

    const RoleMap& roles;
    const double baseBpm;

    void setBpm(double newBpm)      { tempo = juce::jlimit(30.0, 400.0, newBpm); }
    double bpm() const              { return tempo; }
    double beatMs() const           { return 60000.0 / tempo; }
    void advance(double beats)      { cursorMs += beats * beatMs(); }
    void cue(const juce::String& t) { seq.cues.push_back({ cursorMs, t }); }

    /** Note-on `beat` quarter-notes after the cursor. Notes the kit lacks (-1) are skipped. */
    void hit(double beat, int note, int velocity)
    {
        if (note >= 0)
            seq.events.push_back({ juce::jmax(0.0, cursorMs + beat * beatMs()),
                                   note, juce::jlimit(1, 127, velocity) });
    }

    /** Main stroke preceded by a quiet grace note — the rudiment FlamKit is named after. */
    void flam(double beat, int note, int velocity)
    {
        constexpr double graceLeadMs = 28.0;
        if (note < 0)
            return;
        const double mainMs = cursorMs + beat * beatMs();
        seq.events.push_back({ juce::jmax(0.0, mainMs - graceLeadMs), note, juce::jlimit(1, 127, velocity / 3) });
        seq.events.push_back({ juce::jmax(0.0, mainMs), note, juce::jlimit(1, 127, velocity) });
    }

    /** Plays one bar of drum tab and advances the cursor past it. */
    void bar(std::initializer_list<Lane> lanes, double beatsPerBar = 4.0)
    {
        for (const auto& lane : lanes)
        {
            const auto numSteps = static_cast<int>(std::strlen(lane.steps));
            for (int i = 0; i < numSteps; ++i)
            {
                int velocity = 0;
                bool isFlam = false;
                switch (lane.steps[i])
                {
                    case 'g': velocity = 24;  break;
                    case 's': velocity = 56;  break;
                    case 'x': velocity = 90;  break;
                    case 'X': velocity = 118; break;
                    case 'f': velocity = 114; isFlam = true; break;
                    default:  break;
                }
                if (velocity == 0)
                    continue;

                // A little velocity drift keeps repeated strokes from landing on one layer.
                velocity += jitter.nextInt(juce::Range<int>(-4, 5));
                const double beat = beatsPerBar * i / numSteps;
                if (isFlam) flam(beat, lane.note, velocity);
                else        hit(beat, lane.note, velocity);
            }
        }
        advance(beatsPerBar);
    }

    void beginScene(const char* id, const juce::String& title)
    {
        seq.scenes.push_back({ id, title, cursorMs, cursorMs });
    }

    void endScene(double ringOutMs)
    {
        cursorMs += ringOutMs;
        seq.scenes.back().endMs = cursorMs;
    }

    double positionMs() const { return cursorMs; }

private:
    Sequence& seq;
    double tempo;
    double cursorMs{250.0};        // short lead-in so the first transient isn't at sample 0
    juce::Random jitter{0x464C414D};   // fixed seed: the demo is identical on every run
};

using Lane = Builder::Lane;

juce::String describe(const MappedPiece& piece)
{
    juce::String text = piece.name + "  (note " + juce::String(piece.midiNote) + ")  |  "
                      + juce::String(static_cast<int>(piece.layerVelocities.size())) + " layer"
                      + (piece.layerVelocities.size() == 1 ? "" : "s");
    if (piece.maxRoundRobins() > 1)
        text += "  |  up to " + juce::String(piece.maxRoundRobins()) + " round-robins";
    return text;
}

// First piece of each listed role, without repeats — the kit's "core" voices.
std::vector<const MappedPiece*> corePieces(const RoleMap& roles, std::initializer_list<Role> wanted)
{
    std::vector<const MappedPiece*> result;
    auto add = [&](const MappedPiece* piece)
    {
        if (piece != nullptr && std::find(result.begin(), result.end(), piece) == result.end())
            result.push_back(piece);
    };

    for (const auto role : wanted)
    {
        const auto matches = roles.in(role);
        if (matches.empty())
            continue;
        add(matches.front());
        if (role == Role::Tom)
            add(matches.back());   // highest and lowest tom
    }
    return result;
}

// ---------------------------------------------------------------------------
// Fills — one bar each, ending on the bar line so the next downbeat lands clean
// ---------------------------------------------------------------------------

void fillBar(Builder& b, int style, int variant)
{
    const auto& r = b.roles;
    const int snare = r.note(Role::Snare, variant), kick = r.note(Role::Kick, variant);
    const int hat = r.note(Role::HatClosed, variant);
    const int tomHi = r.tom(0, 3), tomMid = r.tom(1, 3), tomLo = r.tom(2, 3);

    switch (style % 3)
    {
        case 0:   // half a bar of groove, then two beats down the kit
            b.bar({ { hat,    "X-x-X-x---------" },
                    { kick,   "X-------x-------" },
                    { snare,  "----X---xx------" },
                    { tomHi,  "----------xx----" },
                    { tomMid, "------------xx--" },
                    { tomLo,  "--------------xX" } });
            break;

        case 1:   // full bar of 16ths, four per drum, accent leading each group
            b.bar({ { snare,  "Xxxx------------" },
                    { tomHi,  "----Xxxx--------" },
                    { tomMid, "--------Xxxx----" },
                    { tomLo,  "------------XxxX" },
                    { kick,   "x---x---x---x---" } });
            break;

        default:  // flams against kick, tumbling onto the low toms
            b.bar({ { snare,  "f--gf--gf-f-----" },
                    { kick,   "--x---x---------" },
                    { tomHi,  "------------xx--" },
                    { tomLo,  "--------------XX" } });
            break;
    }
}

// ---------------------------------------------------------------------------
// Scenes
// ---------------------------------------------------------------------------

void sceneTour(Builder& b)
{
    b.setBpm(96.0);
    for (const auto& piece : b.roles.all())
    {
        b.cue(juce::String(roleName(piece.role)).paddedRight(' ', 11) + describe(piece));
        b.hit(0.0, piece.midiNote, 45);
        b.hit(0.5, piece.midiNote, 85);
        b.hit(1.0, piece.midiNote, 122);
        b.advance(isCymbal(piece.role) ? 4.0 : 2.0);
    }
}

void sceneLayers(Builder& b)
{
    b.setBpm(100.0);
    const auto pieces = corePieces(b.roles, { Role::Kick, Role::Snare, Role::HatClosed,
                                              Role::Tom, Role::Ride, Role::Crash });
    for (const auto* piece : pieces)
    {
        const bool cymbal = isCymbal(piece->role);
        const size_t maxSteps = cymbal ? 8 : 16;

        // One hit per layer where the kit has enough of them; thin them out evenly when it
        // has more than fit, and fall back to a plain ramp for single-layer pieces.
        std::vector<int> velocities = piece->layerVelocities;
        if (velocities.size() > maxSteps)
        {
            std::vector<int> thinned;
            for (size_t i = 0; i < maxSteps; ++i)
                thinned.push_back(velocities[i * (velocities.size() - 1) / (maxSteps - 1)]);
            velocities = thinned;
        }
        else if (velocities.size() < 6)
        {
            velocities.clear();
            for (int i = 0; i < 8; ++i)
                velocities.push_back(10 + i * 117 / 7);
        }

        b.cue(describe(*piece) + "  -  crescendo v" + juce::String(velocities.front())
              + " -> v" + juce::String(velocities.back()));

        const double step = cymbal ? 1.0 : 0.5;
        for (const int velocity : velocities)
        {
            b.hit(0.0, piece->midiNote, velocity);
            b.advance(step);
        }

        if (! cymbal)   // and back down, skipping every other layer
            for (int i = static_cast<int>(velocities.size()) - 2; i >= 0; i -= 2)
            {
                b.hit(0.0, piece->midiNote, velocities[static_cast<size_t>(i)]);
                b.advance(step);
            }

        b.advance(cymbal ? 3.0 : 1.0);
    }
}

void sceneRoundRobin(Builder& b)
{
    b.setBpm(120.0);
    const auto pieces = corePieces(b.roles, { Role::Kick, Role::Snare, Role::HatClosed,
                                              Role::Tom, Role::Ride });
    for (const auto* piece : pieces)
    {
        // Identical velocity on purpose: any variation you hear is round-robin, not dynamics.
        for (const int velocity : { 104, 60 })
        {
            const int alternatives = piece->layersAtVelocity[static_cast<size_t>(velocity)];
            b.cue(piece->name + "  -  8 identical hits at v" + juce::String(velocity) + "  |  "
                  + (alternatives > 1 ? juce::String(alternatives) + " round-robins"
                                      : juce::String("no round-robin at this velocity (expect machine-gunning)")));
            for (int i = 0; i < 8; ++i)
                b.hit(i * 0.25, piece->midiNote, velocity);
            b.advance(3.0);
        }
    }
}

void sceneAccents(Builder& b)
{
    const auto& r = b.roles;
    const int snare = r.note(Role::Snare), kick = r.note(Role::Kick);
    const int hat = r.note(Role::HatClosed), pedal = r.note(Role::HatPedal);

    b.setBpm(b.baseBpm * 0.9);

    b.cue("Accent moving through ghosted 16ths (on 1, e, &, a)");
    for (const char* snareTab : { "XgggXgggXgggXggg", "gXgggXgggXgggXgg",
                                  "ggXgggXgggXgggXg", "gggXgggXgggXgggX" })
        b.bar({ { snare, snareTab },
                { kick,  "x-------x-------" },
                { pedal, "----x-------x---" } });

    b.cue("Ghost-note funk with accented hi-hat");
    for (int i = 0; i < 2; ++i)
        b.bar({ { hat,   "XsxsXsxsXsxsXsxs" },
                { snare, "--g-X-gg-g-gX-g-" },
                { kick,  "x-----x---x-----" } });

    b.cue("Flams and drags");
    b.bar({ { snare, "f---f---f-f-f---" }, { kick, "--x---x---------" } });
    b.bar({ { snare, "f--gf--gf-g-f-f-" }, { kick, "--x---x---x-----" } });

    b.cue("Crescendo roll, pp -> ff");
    for (int i = 0; i < 32; ++i)
        b.hit(i * 0.25, snare, 10 + juce::roundToInt(i * 117.0 / 31.0));
    b.advance(8.0);

    b.hit(0.0, r.note(Role::Crash), 120);
    b.hit(0.0, kick, 120);
    b.advance(2.0);
}

void sceneChokes(Builder& b)
{
    const auto& r = b.roles;
    if (r.in(Role::HatOpen).empty())
    {
        b.cue("Kit has no open hi-hat - nothing to choke, skipping");
        return;
    }

    const int open = r.note(Role::HatOpen), closed = r.note(Role::HatClosed);
    const int pedal = r.note(Role::HatPedal), kick = r.note(Role::Kick);

    b.setBpm(96.0);

    b.cue("Open hi-hat, left to ring");
    b.hit(0.0, open, 110);
    b.advance(4.0);

    if (! r.in(Role::HatPedal).empty())
    {
        b.cue("Open hi-hat choked by the pedal after one beat");
        for (int i = 0; i < 2; ++i)
        {
            b.hit(0.0, open, 110);
            b.hit(1.0, pedal, 90);
            b.advance(2.0);
        }
    }

    b.cue("Open hi-hat choked by a closed hit after half a beat");
    for (int i = 0; i < 2; ++i)
    {
        b.hit(0.0, open, 110);
        b.hit(0.5, closed, 96);
        b.advance(2.0);
    }

    b.cue("Barking offbeats - open on the 'and', closed on the beat");
    for (int i = 0; i < 2; ++i)
        b.bar({ { closed, "x---x---x---x---" },
                { open,   "--X---X---X---X-" },
                { kick,   "x---x---x---x---" } });
    b.hit(0.0, closed, 100);
    b.advance(1.0);
}

void sceneGrooves(Builder& b)
{
    const auto& r = b.roles;

    // `variant` advances once per groove so alternates (Kick 2, Crash 2, a second ride...)
    // all get played over the course of the scene.
    int variant = 0;

    auto groove = [&](const char* name, double tempoScale, auto&& playBar, auto&& playFill)
    {
        b.setBpm(b.baseBpm * tempoScale);
        b.cue(juce::String(name) + "  -  " + juce::String(juce::roundToInt(b.bpm())) + " BPM");
        b.hit(0.0, r.note(Role::Crash, variant), 112);
        for (int i = 0; i < 3; ++i)
            playBar(variant);
        playFill(variant);
        ++variant;
    };

    groove("Rock 8ths", 1.0,
        [&](int v) { b.bar({ { r.note(Role::HatClosed, v), "X-x-X-x-X-x-X-x-" },
                             { r.note(Role::Snare, v),     "----X-------X---" },
                             { r.note(Role::Kick, v),      "X-------X-x-----" } }); },
        [&](int v) { fillBar(b, 0, v); });

    groove("Funk 16ths, ghost notes and open hat", 0.9,
        [&](int v) { b.bar({ { r.note(Role::HatClosed, v), "xsxsxsxsxsxsxs--" },
                             { r.note(Role::HatOpen, v),   "--------------x-" },
                             { r.note(Role::Snare, v),     "----X--g-g--X--g" },
                             { r.note(Role::Kick, v),      "X--x------xx----" } }); },
        [&](int v) { fillBar(b, 2, v); });

    groove("Half-time shuffle on the ride and bell", 0.85,
        [&](int v) { b.bar({ { r.note(Role::RideBell, v),  "X--X--X--X--" },
                             { r.note(Role::Ride, v),      "--x--x--x--x" },
                             { r.note(Role::Snare, v),     "-g--g-Xg--g-" },
                             { r.note(Role::Kick, v),      "x----x-----x" },
                             { r.note(Role::HatPedal, v),  "---x-----x--" } }); },
        [&](int v) { b.bar({ { r.note(Role::Snare, v),     "xxx---------" },
                             { r.tom(0, 3),                "---xxx------" },
                             { r.tom(1, 3),                "------xxx---" },
                             { r.tom(2, 3),                "---------xxX" },
                             { r.note(Role::Kick, v),      "x--x--x--x--" } }); });

    groove("Tom groove", 1.0,
        [&](int v) { b.bar({ { r.tom(2, 3),                "x-xx----x-xx----" },
                             { r.tom(1, 3),                "------x-------x-" },
                             { r.tom(0, 3),                "-------x-------x" },
                             { r.note(Role::Snare, v),     "----X-------X---" },
                             { r.note(Role::Kick, v),      "x---x---x---x---" },
                             { r.note(Role::HatPedal, v),  "--x---x---x---x-" } }); },
        [&](int v) { fillBar(b, 1, v); });

    groove("Four-on-the-floor with open-hat offbeats", 1.1,
        [&](int v) { b.bar({ { r.note(Role::HatClosed, v), "s---s---s---s---" },
                             { r.note(Role::HatOpen, v),   "--x---x---x---x-" },
                             { r.note(Role::Snare, v),     "----X-------X---" },
                             { r.note(Role::Kick, v),      "X---X---X---X---" } }); },
        [&](int v) { fillBar(b, 0, v); });

    // Two kick pieces alternate like two pedals when the kit has them.
    groove("Double-kick with china", 1.4,
        [&](int v) { b.bar({ { r.note(Role::Kick, v),      "x-x-x-x-x-x-x-x-" },
                             { r.note(Role::Kick, v + 1),  "-x-x-x-x-x-x-x-x" },
                             { r.note(Role::Snare, v),     "----X-------X---" },
                             { r.note(Role::China, v),     "X---x---X---x---" } }); },
        [&](int v) { fillBar(b, 1, v); });

    groove("6/8 ballad with side stick", 0.75,
        [&](int v) { b.bar({ { r.note(Role::Ride, v),      "XsxXsx" },
                             { r.note(Role::SideStick, v), "---x--" },
                             { r.note(Role::Kick, v),      "x----s" } }, 3.0); },
        [&](int v) { b.bar({ { r.note(Role::Ride, v),      "x-x-x-------" },
                             { r.note(Role::Kick, v),      "x-----------" },
                             { r.note(Role::Snare, v),     "------xx----" },
                             { r.tom(0, 3),                "--------xx--" },
                             { r.tom(2, 3),                "----------xX" } }, 3.0); });

    b.hit(0.0, r.note(Role::Crash, variant), 118);
    b.hit(0.0, r.note(Role::Kick), 118);
    b.advance(3.0);
}

void sceneTempo(Builder& b)
{
    const auto& r = b.roles;
    const int snare = r.note(Role::Snare), kick = r.note(Role::Kick);

    // The same two bars at every tempo, so the only thing changing is hit density.
    for (const int bpm : { 60, 90, 120, 150, 180, 210, 240 })
    {
        b.setBpm(bpm);
        b.cue(juce::String(bpm) + " BPM");
        b.hit(0.0, r.note(Role::Crash), 105);
        b.bar({ { r.note(Role::HatClosed), "X-x-X-x-X-x-X-x-" },
                { snare,                   "----X--g-g--X---" },
                { kick,                    "X-------x-x-----" } });
        fillBar(b, 1, 0);
    }
    b.hit(0.0, r.note(Role::Crash), 115);
    b.hit(0.0, kick, 115);
    b.advance(6.0);

    b.cue("Accelerando roll around the kit, 80 -> 280 BPM");
    const std::array<int, 4> rollDrums { snare, r.tom(0, 3), r.tom(1, 3), r.tom(2, 3) };
    constexpr int rollSteps = 128;
    for (int i = 0; i < rollSteps; ++i)
    {
        b.setBpm(80.0 * std::pow(280.0 / 80.0, static_cast<double>(i) / (rollSteps - 1)));
        b.hit(0.0, rollDrums[static_cast<size_t>((i / 4) % 4)], i % 4 == 0 ? 116 : 84);
        b.advance(0.25);
    }

    b.setBpm(260.0);
    b.cue("Blast beat  -  260 BPM");
    for (int i = 0; i < 2; ++i)
        b.bar({ { kick,                "x-x-x-x-x-x-x-x-" },
                { snare,               "-x-x-x-x-x-x-x-x" },
                { r.note(Role::Ride),  "x---x---x---x---" } });
    b.hit(0.0, r.note(Role::China), 120);
    b.hit(0.0, kick, 120);
    b.advance(4.0);
}

void sceneStress(Builder& b)
{
    const auto& pieces = b.roles.all();
    if (pieces.empty())
        return;

    b.setBpm(200.0);
    b.cue("All " + juce::String(static_cast<int>(pieces.size()))
          + " pieces in rotation, three per 32nd note at 200 BPM");

    constexpr int steps = 4 * 32;   // four bars of 32nds
    for (int step = 0; step < steps; ++step)
    {
        for (int k = 0; k < 3; ++k)
        {
            const auto& piece = pieces[static_cast<size_t>(step * 3 + k) % pieces.size()];
            b.hit(0.0, piece.midiNote, 96 + (step * 7 + k * 13) % 32);
        }
        b.advance(0.125);
    }
}

struct SceneDef
{
    SceneInfo info;
    const char* title;
    void (*build)(Builder&);
    double ringOutMs;
};

const std::vector<SceneDef>& sceneDefs()
{
    static const std::vector<SceneDef> defs {
        { { "tour",       "every piece in the kit, soft / medium / hard",                 true  },
          "Kit tour - every piece, soft / medium / hard",        sceneTour,       1500.0 },
        { { "layers",     "one hit per velocity layer on the core pieces",                true  },
          "Velocity layers - one hit per layer",                 sceneLayers,     1500.0 },
        { { "roundrobin", "repeated identical hits, to expose (missing) round-robins",    true  },
          "Round-robin - repeated identical hits",               sceneRoundRobin, 1000.0 },
        { { "accents",    "moving accents, ghost notes, flams, crescendo roll",           true  },
          "Accents, ghost notes, flams and rolls",               sceneAccents,    2000.0 },
        { { "chokes",     "open hi-hat cut off by pedal and closed hits",                 true  },
          "Choke groups - open hi-hat cut-offs",                 sceneChokes,     1500.0 },
        { { "grooves",    "seven full-kit grooves with fills, rotating alternate pieces", true  },
          "Full-kit grooves",                                    sceneGrooves,    2500.0 },
        { { "tempo",      "one groove at 60-240 BPM, an accelerando roll, a blast beat",  true  },
          "Tempo sweep - 60 to 260 BPM",                         sceneTempo,      2500.0 },
        { { "stress",     "dense all-piece barrage for CPU / voice-stealing checks",      false },
          "Stress - dense polyphony",                            sceneStress,     4000.0 },
    };
    return defs;
}

} // namespace

const std::vector<SceneInfo>& sceneCatalog()
{
    static const std::vector<SceneInfo> catalog = []
    {
        std::vector<SceneInfo> result;
        for (const auto& def : sceneDefs())
            result.push_back(def.info);
        return result;
    }();
    return catalog;
}

Sequence buildSequence(const DrumKit& kit, const Options& options)
{
    Sequence sequence;
    const RoleMap roles(kit);
    Builder builder(roles, sequence, options.bpm);

    juce::StringArray wanted = options.scenes;
    if (wanted.isEmpty())
        for (const auto& def : sceneDefs())
            if (def.info.inDefaultSet)
                wanted.add(def.info.id);

    for (const auto& id : wanted)
        for (const auto& def : sceneDefs())
            if (id == def.info.id)
            {
                builder.beginScene(def.info.id, def.title);
                def.build(builder);
                builder.endScene(def.ringOutMs);
            }

    std::stable_sort(sequence.events.begin(), sequence.events.end(),
                     [](const Event& a, const Event& b) { return a.timeMs < b.timeMs; });
    std::stable_sort(sequence.cues.begin(), sequence.cues.end(),
                     [](const Cue& a, const Cue& b) { return a.timeMs < b.timeMs; });

    sequence.lengthMs = builder.positionMs();
    return sequence;
}

// ===========================================================================
// Lint
// ===========================================================================

std::vector<LintIssue> lintKit(const DrumKit& kit)
{
    using Severity = LintIssue::Severity;
    std::vector<LintIssue> issues;
    auto report = [&](Severity severity, const juce::String& message)
    {
        issues.push_back({ severity, message });
    };

    std::array<juce::String, 128> noteOwner;

    for (const auto& piece : kit.pieces)
    {
        if (piece.midiNote < 0 || piece.midiNote > 127)
        {
            report(Severity::Error, "'" + piece.name + "' has MIDI note " + juce::String(piece.midiNote)
                                    + " (must be 0-127) and can never be played");
            continue;
        }

        auto& owner = noteOwner[static_cast<size_t>(piece.midiNote)];
        if (owner.isNotEmpty())
            report(Severity::Warning, "'" + piece.name + "' shares MIDI note " + juce::String(piece.midiNote)
                                      + " with '" + owner + "' - only the first is reachable");
        else
            owner = piece.name;

        if (piece.articulations.size() > 1)
            report(Severity::Info, "'" + piece.name + "' defines " + juce::String(static_cast<int>(piece.articulations.size()))
                                   + " articulations - the engine currently plays only the first");

        // A sustain level below 1.0 fades the recording on every hit, on top of the decay
        // the sample already contains. Heard as a level drop at a fixed time into long tails.
        if (! piece.articulations.empty())
        {
            const auto& envelope = piece.articulations.front();
            if (envelope.sustainLevel < 0.999f)
            {
                const auto target = envelope.sustainLevel <= 0.0f
                    ? juce::String("silence")
                    : juce::String(juce::roundToInt(envelope.sustainLevel * 100.0f)) + "% ("
                          + juce::String(20.0 * std::log10(static_cast<double>(envelope.sustainLevel)), 1) + " dB)";
                report(Severity::Warning, "'" + piece.name + "' envelope fades each hit to " + target + " over "
                                          + juce::String(envelope.decayTime, 2)
                                          + " s - set sustainLevel to 1.0 to play the samples as recorded");
            }
        }

        int missing = 0, total = 0;
        juce::String firstMissing;
        for (const auto& articulation : piece.articulations)
            for (const auto& layer : articulation.layers)
            {
                ++total;
                if (! layer.sampleFile.existsAsFile())
                    if (missing++ == 0)
                        firstMissing = layer.sampleFile.getFullPathName();
            }

        if (missing > 0)
            report(Severity::Error, "'" + piece.name + "': " + juce::String(missing) + " of " + juce::String(total)
                                    + " sample files missing (first: " + firstMissing + ")");
    }

    const RoleMap roles(kit);

    for (const auto& piece : roles.all())
    {
        // Collapse uncovered velocities into ranges: "1-8, 120-127".
        juce::StringArray gaps;
        for (int v = 1; v <= 127; ++v)
        {
            if (piece.layersAtVelocity[static_cast<size_t>(v)] != 0)
                continue;
            int end = v;
            while (end < 127 && piece.layersAtVelocity[static_cast<size_t>(end + 1)] == 0)
                ++end;
            gaps.add(end == v ? juce::String(v) : juce::String(v) + "-" + juce::String(end));
            v = end;
        }
        if (! gaps.isEmpty())
            report(Severity::Warning, "'" + piece.name + "' has no layer for velocities " + gaps.joinIntoString(", ")
                                      + " - the engine plays the nearest layer there instead");
    }

    for (const auto role : { Role::Kick, Role::Snare, Role::HatClosed })
        if (roles.in(role).empty())
            report(Severity::Info, juce::String("No piece recognised as '") + roleName(role)
                                   + "' - demo patterns substitute the nearest alternative or skip it");

    // An open hi-hat that nothing can choke rings through closed hits — almost always a kit bug.
    std::vector<int> closingGroups;
    for (const auto role : { Role::HatClosed, Role::HatPedal })
        for (const auto* piece : roles.in(role))
            closingGroups.push_back(piece->chokeGroup);

    if (! closingGroups.empty())
        for (const auto* open : roles.in(Role::HatOpen))
            if (open->chokeGroup < 0
                || std::find(closingGroups.begin(), closingGroups.end(), open->chokeGroup) == closingGroups.end())
                report(Severity::Warning, "'" + open->name + "' shares no choke group with a closed or pedal hi-hat"
                                          " - it will ring through closed hits");

    return issues;
}

} // namespace flam::demo
