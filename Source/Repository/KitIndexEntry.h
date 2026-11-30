// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <vector>

namespace flam {

/**
 * One downloadable archive of a kit: a (sample rate x sampling depth) pair.
 *
 * Index formatVersion 2 lists these under a kit's "variants" array. An entry
 * that only has the legacy top-level downloadUrl gets one synthesized variant
 * (isLegacy = true), so every downloadable kit has at least one variant.
 */
struct KitVariant
{
    /** One piece of a split archive. Pieces are concatenated in order. */
    struct Part
    {
        juce::String url;
        int64_t      sizeBytes{0};       // 0 = unknown
        juce::String checksumSha256;     // optional, lower-case hex; used to name a bad part
    };

    int               sampleRate{0};     // Hz; 0 = not stated (legacy entries)
    juce::String      depth;             // sampling depth label ("lite", "full"); empty for legacy
    juce::String      downloadUrl;       // single archive (empty when `parts` is used)
    std::vector<Part> parts;             // split archive, reassembled before verification
    int64_t           sizeBytes{0};      // whole (reassembled) archive; 0 = unknown
    juce::String      checksumSha256;    // SHA-256 of the whole archive, lower-case hex (required to install)
    int               derivedFromRate{0};// rate of the master this was resampled from; 0 = native/unknown
    bool              isNative{false};   // recorded at the kit's native rate (the master)
    bool              isLegacy{false};   // synthesized from a pre-variant entry
    bool              isInstalled{false};// set by RepositoryManager from the install manifests

    bool hasDownload() const noexcept { return downloadUrl.isNotEmpty() || ! parts.empty(); }

    /** "48000-full", "44100-lite", "48000"; empty for the legacy variant. Unique per kit. */
    juce::String key() const
    {
        if (isLegacy)
            return {};
        auto k = juce::String (sampleRate);
        return depth.isNotEmpty() ? k + "-" + depth : k;
    }
};

/** One kit entry from a remote repository index. */
struct KitIndexEntry
{
    juce::String id, name, author, version, description;
    juce::String license, licenseUrl;
    juce::String downloadUrl, coverImageUrl;   // downloadUrl: legacy single archive (old clients)
    juce::String repoName;     // display name of the repo this entry came from
    int64_t sizeBytes{0};      // legacy archive size
    int drumPieceCount{0}, sampleCount{0};
    juce::String checksumSha256;               // legacy archive checksum
    juce::StringArray tags, channels;

    int nativeSampleRate{0};                   // rate the kit was recorded at; 0 = not stated
    std::vector<KitVariant> variants;          // downloadable archives (>= 1 when downloadable)

    /** True when any variant (or a pre-variant install) of this kit is on disk.
        Set by RepositoryManager after cross-referencing the local kits folder. */
    bool isInstalled{false};

    const KitVariant* findVariant (const juce::String& variantKey) const
    {
        for (const auto& v : variants)
            if (v.key() == variantKey)
                return &v;
        return nullptr;
    }
};

} // namespace flam
