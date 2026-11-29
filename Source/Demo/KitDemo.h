// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <array>
#include <vector>

namespace flam {

struct DrumKit;

/**
 * Kit demo / test-sequence generation.
 *
 * Turns any loaded DrumKit into a timed list of note-on events that exercises the
 * whole kit: every piece, every velocity layer, round-robins, choke groups, accents,
 * full-kit grooves and a tempo sweep. Pure logic — no audio, no engine — so the same
 * sequence can drive the offline renderer, a live audio device, or a plugin UI.
 */
namespace demo {

// ---------------------------------------------------------------------------
// Roles — what a kit piece *is*, independent of its MIDI note
// ---------------------------------------------------------------------------

enum class Role
{
    Kick, Snare, SideStick, HatClosed, HatPedal, HatOpen,
    Tom, Crash, China, Ride, RideBell, Other
};

constexpr int numRoles = 12;

const char* roleName(Role role) noexcept;

struct MappedPiece
{
    juce::String name;
    int  midiNote{-1};
    Role role{Role::Other};
    int  chokeGroup{-1};

    /** One MIDI velocity (1-127) per distinct velocity layer, ascending. Playing these
     *  in order triggers every layer of the piece exactly once. */
    std::vector<int> layerVelocities;

    /** Number of sample layers the engine can choose between at each MIDI velocity
     *  (index 0 unused). 0 = no layer covers that velocity; >1 = round-robins. */
    std::array<int, 128> layersAtVelocity{};

    int maxRoundRobins() const noexcept;
};

/** Classifies every reachable piece of a kit into a Role (by name, then GM note). */
class RoleMap
{
public:
    explicit RoleMap(const DrumKit& kit);

    /** Every reachable piece, grouped by role (toms high → low). */
    const std::vector<MappedPiece>& all() const noexcept { return pieces; }

    /** Pieces with exactly this role, best candidate first. */
    std::vector<const MappedPiece*> in(Role role) const;

    /** MIDI note for a role. `variant` cycles through alternates (Kick, Kick 2, ...).
     *  Falls back to a musically related role when the kit lacks this one; returns
     *  -1 only when nothing suitable exists. */
    int note(Role role, int variant = 0) const;

    /** MIDI note of the tom at position `index` of `of` (0 = highest), spread over
     *  however many toms the kit has. Falls back to the snare for tom-less kits. */
    int tom(int index, int of) const;

    const MappedPiece* find(int midiNote) const;

private:
    std::vector<MappedPiece> pieces;
};

// ---------------------------------------------------------------------------
// Sequence
// ---------------------------------------------------------------------------

struct Event
{
    double timeMs{0.0};
    int note{0};
    int velocity{0};   // 1-127
};

/** A line of text to show when playback reaches timeMs (e.g. "Snare — 12 layers"). */
struct Cue
{
    double timeMs{0.0};
    juce::String text;
};

struct Scene
{
    juce::String id;
    juce::String title;
    double startMs{0.0};
    double endMs{0.0};   // includes ring-out; equals the next scene's startMs
};

struct Sequence
{
    std::vector<Event> events;   // sorted by timeMs
    std::vector<Scene> scenes;   // contiguous, in playback order
    std::vector<Cue>   cues;     // sorted by timeMs
    double lengthMs{0.0};
};

struct SceneInfo
{
    const char* id;
    const char* summary;
    bool inDefaultSet;
};

/** Every scene buildSequence() understands, in default playback order. */
const std::vector<SceneInfo>& sceneCatalog();

struct Options
{
    /** Scene ids, played in the order given. Empty = every scene in the default set. */
    juce::StringArray scenes;

    /** Base tempo. The tempo scene ignores it (it sweeps a fixed range). */
    double bpm{110.0};
};

Sequence buildSequence(const DrumKit& kit, const Options& options);

// ---------------------------------------------------------------------------
// Static kit checks
// ---------------------------------------------------------------------------

struct LintIssue
{
    enum class Severity { Info, Warning, Error };
    Severity severity{Severity::Warning};
    juce::String message;
};

/** Problems visible from the kit definition alone: missing sample files, MIDI notes
 *  claimed twice, velocities no layer covers, envelopes that fade the recording,
 *  hi-hats that don't choke each other. */
std::vector<LintIssue> lintKit(const DrumKit& kit);

} // namespace demo
} // namespace flam
