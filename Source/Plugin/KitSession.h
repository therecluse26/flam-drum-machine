// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <juce_data_structures/juce_data_structures.h>
#include <functional>
#include <memory>
#include <vector>

namespace flam {

struct DrumKit;

/**
 * Identifies the kit a session uses. The absolute path is tried first; the name and directory
 * name let the kit be found again after it moves (see findKit()).
 *
 * A kit installed from a repository is one sample-rate variant of a kit (flamkit-install.json).
 * Its identity is then the kit id plus the sampling depth: the rate is chosen at load time
 * from what is installed and the host rate, so `path` is just where the last-loaded variant
 * was. The variant fields are empty / 0 for any other kit and are not written for it.
 */
struct KitReference
{
    juce::String path;     // absolute path of flamkit.yaml when the session was saved
    juce::String name;     // kit name from flamkit.yaml (`name:`); may be empty mid-load
    juce::String dirName;  // name of the directory that holds flamkit.yaml

    juce::String kitId;         // installed variant: repository kit id; empty for other kits
    juce::String depth;         // installed variant: sampling depth ("lite", "full"; may be empty)
    int sampleRate = 0;         // installed variant: rate of the variant at `path`
    int sessionSampleRate = 0;  // installed variant: host rate when saved; predicts the variant
                                // to load when a restore arrives before prepareToPlay. 0 = unknown

    static const juce::Identifier treeType;  // "Kit"

    bool isEmpty() const noexcept
    {
        return path.isEmpty() && name.isEmpty() && dirName.isEmpty() && kitId.isEmpty();
    }

    /** True when this refers to an installed repository variant (kitId is known). */
    bool isVariant() const noexcept { return kitId.isNotEmpty(); }

    /** Name for the UI: the kit name, else the directory name, else the path. */
    juce::String getDisplayName() const;

    static KitReference forFile(const juce::File& kitFile, const juce::String& kitName = {});

    juce::ValueTree toValueTree() const;
    static KitReference fromValueTree(const juce::ValueTree& tree);

    bool operator==(const KitReference&) const = default;
};

/**
 * Finds the flamkit.yaml a reference points to: the saved path if it still exists, otherwise a
 * kit under one of searchRoots whose directory name and kit name match. A root's direct
 * sub-directories are kit directories, or repository installs whose kit sits one level further
 * down (kitindex::kitFilesBelow()). When the reference has a name, a candidate is accepted
 * only if its name matches, so another kit is never substituted. Returns File{} if not found.
 * Does file I/O and YAML parsing — call from a background thread.
 */
juce::File findKit(const KitReference& reference, const juce::Array<juce::File>& searchRoots);

/**
 * Lines a saved mixer state's channels up with a channel layout before Mixer::setState(),
 * which matches channels by position. When every saved channel and every layout channel has a
 * name, the names are unique on each side, and at least one is shared, each saved channel
 * moves to the position of its name (a kit whose microphones were reordered or added to since
 * the save), and saved channels the layout does not name are dropped, so their strips start
 * fresh. Otherwise the state is returned as it is: matched by position. Master settings are
 * never touched.
 */
juce::ValueTree matchChannelsToLayout(const juce::ValueTree& mixerState, const std::vector<juce::String>& layout);

/** Kit lifecycle state the processor reports to its editor. */
enum class KitStatus
{
    None,     // no kit requested, or the session explicitly has no kit
    Loading,  // a load or restore is in flight
    Loaded,   // the kit is in the engine and the mixer is configured for it
    Missing,  // the session's kit could not be found; the reference is kept for saving
    Failed    // the kit file was found but could not be parsed
};

/** Snapshot of the processor's kit lifecycle (see FlamAudioProcessor::getKitSnapshot). */
struct KitSnapshot
{
    KitStatus status = KitStatus::None;
    KitReference reference;              // the kit this session refers to (what gets saved)
    juce::File file;                     // where it was loaded from; empty unless Loaded
    std::shared_ptr<const DrumKit> kit;  // parsed metadata (pads, channels); null unless Loaded
    juce::String error;                  // reason for Missing / Failed
    juce::String warning;                // an offline render went ahead without this request's
                                         // kit (it was still loading when the offline wait ran
                                         // out), or had gaps (streamed samples that did not
                                         // arrive from disk in time); kept until the next load
                                         // or restore. The gaps arrive without a change message:
                                         // see FlamAudioProcessor::getKitWarningSerial()
    juce::uint32 generation = 0;         // increments on every load/restore/variant-switch request
    double hostSampleRate = 0.0;         // last prepareToPlay() rate; 0 before the first one
};

/**
 * Where the processor looks for kits. The defaults read the shared FLAM settings file; tests
 * inject their own so they never touch the user's settings.
 */
struct KitLocations
{
    std::function<juce::File()> defaultKit;                // kit for a brand-new instance; File{} = none
    std::function<juce::Array<juce::File>()> searchRoots;  // searched when a saved path is gone

    static KitLocations fromSettings();
};

/**
 * The FLAM settings file shared by every instance (the PropertiesFile the editor has always
 * used): the kit library (`kitPaths`) and the last kit the user picked (`lastLoadedKit`).
 * Each call opens the file fresh, so concurrent instances see each other's writes.
 */
namespace KitSettings
{
    juce::PropertiesFile::Options options();

    /** Kits listed in the library that still exist on disk, in library order. */
    std::vector<juce::File> getLibraryKits();
    void setLibraryKits(const std::vector<juce::File>& kits);

    juce::File getLastLoadedKit();
    void setLastLoadedKit(const juce::File& kitFile);

    /** <userAppData>/FlamKit/kits — where RepositoryManager installs downloaded kits. */
    juce::File getRepositoryKitsDirectory();

    /** Default kit for a new instance: lastLoadedKit if it is in the library, else the first
        library kit, else File{}. */
    juce::File chooseDefaultKit();

    /** Directories searched for a moved kit: the parents of every library kit's directory,
        plus the repository install directory. */
    juce::Array<juce::File> getSearchRoots();
}

} // namespace flam
