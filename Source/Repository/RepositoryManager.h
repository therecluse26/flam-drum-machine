// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

#include <juce_core/juce_core.h>
#include <juce_data_structures/juce_data_structures.h>
#include <juce_cryptography/juce_cryptography.h>
#include <juce_graphics/juce_graphics.h>
#include "KitIndexEntry.h"
#include "KitIndex.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <set>
#include <vector>

namespace flam {

/**
 * Manages remote kit repository subscriptions, index fetching, kit downloads,
 * and cover art caching. All network I/O runs on an internal ThreadPool.
 *
 * Caller contract:
 *   - addListener / removeListener must be called from the JUCE message thread.
 *   - All Listener callbacks are dispatched on the JUCE message thread.
 *   - refreshAllIndices / downloadKit / getCoverImage are safe to call from any
 *     non-audio thread (they enqueue jobs immediately and return).
 */
class RepositoryManager
{
public:
    // -------------------------------------------------------------------------
    // Listener interface
    // -------------------------------------------------------------------------
    struct Listener
    {
        virtual ~Listener() = default;
        virtual void repositoryRefreshed() = 0;
        virtual void repositoryFetchFailed (const juce::String& url, const juce::String& error) = 0;
        virtual void kitDownloadProgress (const juce::String& kitId, float progress) = 0;
        virtual void kitDownloadComplete (const juce::String& kitId, const juce::File& kitYaml) = 0;
        virtual void kitDownloadFailed   (const juce::String& kitId, const juce::String& error) = 0;
        virtual void coverImageReady     (const juce::String& kitId, const juce::Image& img) = 0;
    };

    // -------------------------------------------------------------------------
    RepositoryManager();
    /** Install kits below `kitsRoot` instead of <userAppData>/FlamKit/kits
        (tests, portable installs). An empty File means the default. */
    explicit RepositoryManager (const juce::File& kitsRoot);
    ~RepositoryManager();

    void addListener    (Listener* l);
    void removeListener (Listener* l);

    // -------------------------------------------------------------------------
    // Repository URL management
    // -------------------------------------------------------------------------

    /** Add a user-supplied repo URL. Persists across restarts. */
    void addRepo    (const juce::String& url);
    /** Remove a repo URL. Has no effect if the URL is not in the list. */
    void removeRepo (const juce::String& url);
    /** Returns the current ordered list of repo URLs (official first). */
    juce::StringArray getRepoUrls() const;

    // -------------------------------------------------------------------------
    // Index management
    // -------------------------------------------------------------------------

    /**
     * Fetch all registered repo indices on a background thread, merge the
     * results, and fire Listener::repositoryRefreshed() on the message thread.
     *
     * Must NOT be called from the audio thread — this method submits work to
     * the internal ThreadPool and returns immediately, but network I/O on a
     * real-time callback would violate plugin host contracts.
     *   jassert(!juce::MessageManager::getInstance()->isThisTheMessageThread())
     * would catch accidental message-thread blocking; audio-thread misuse is
     * guarded by convention (no juce::ThreadPool access is RT-safe).
     */
    void refreshAllIndices();

    /** Returns a snapshot of the merged kit list. Thread-safe. */
    std::vector<KitIndexEntry> getKits() const;

    /**
     * Replace the kit list with one parsed from an index document already in
     * memory (offline/local indices and tests). Runs the same installed-state
     * cross-reference as refreshAllIndices() and returns the parse warnings.
     * Synchronous; does not notify listeners.
     */
    juce::StringArray setIndexFromJson (const juce::String& json, const juce::String& repoName);

    // -------------------------------------------------------------------------
    // Download & cover art
    // -------------------------------------------------------------------------

    /**
     * Download, verify (SHA-256, required), and extract the best variant of the
     * kit for the preferred sample rate set with setPreferredSampleRate() (by
     * default none, which selects the kit's native-rate variant). Kept for the
     * existing call sites; see the overload below.
     */
    void downloadKit (const juce::String& kitId);

    /**
     * Download the variant of `kitId` that best matches `preferredSampleRate`
     * (exact rate, else the kit's native rate, else the first listed; see
     * kitindex::selectVariant) and `preferredDepth` ("lite"/"full"; empty =
     * the publisher's default order). Fires kitDownloadProgress /
     * kitDownloadComplete / kitDownloadFailed (keyed by kitId) on the message
     * thread. Installs into <kitsRoot>/<id>@<rate>-<depth>/ (legacy single-
     * archive entries: <kitsRoot>/<id>/), so variants never overwrite each other.
     */
    void downloadKit (const juce::String& kitId, double preferredSampleRate,
                      const juce::String& preferredDepth = {});

    /** Default rate used by downloadKit(kitId). <= 0 = no preference (native).
        The plugin editor sets it to the session (host) sample rate, so a
        download from the browser fetches the variant the session plays. */
    void   setPreferredSampleRate (double sampleRate) noexcept { preferredSampleRate_.store (sampleRate); }
    double getPreferredSampleRate() const noexcept             { return preferredSampleRate_.load(); }

    /** Every installed variant of a kit, from the install manifests on disk. */
    std::vector<kitindex::InstalledVariant> getInstalledVariants (const juce::String& kitId) const;

    /** The kits root this manager installs into. */
    juce::File getKitsRoot() const { return kitsRoot_; }

    /** Progress callback for installVariant(): fraction 0..1 of the bytes downloaded. */
    using ProgressFn = std::function<void (float)>;

    /**
     * Blocking core of downloadKit(): fetch (joining split parts), verify the
     * whole archive's SHA-256 (and size, when stated), reject unsafe archive
     * entries (absolute paths, "..", symlinks), extract into a staging folder,
     * write flamkit-install.json, then move it into place. Returns the kit file
     * in `kitYamlOut`. Call from a background thread only; `cancel` is polled
     * while downloading, verifying and extracting, and a cancelled install
     * leaves the kits root as it was.
     */
    juce::Result installVariant (const KitIndexEntry& entry, const KitVariant& variant,
                                 const ProgressFn& progress, const std::atomic<bool>& cancel,
                                 juce::File& kitYamlOut) const;

    /** Test seam: if set, installVariant() calls it on its own thread with each
        file it has just extracted into its staging folder. Set it before an
        install starts. */
    std::function<void (const juce::File&)> onFileExtracted;

    /** Test seam: if set, installVariant() calls it on its own thread while it
        hashes the downloaded archive, with the bytes hashed so far. Set it
        before an install starts. */
    std::function<void (juce::int64)> onBytesVerified;

    /**
     * Async fetch/cache of cover art for an entry. If the cover is already
     * cached on disk it is loaded directly without a network request.
     * Fires coverImageReady on the message thread.
     */
    void getCoverImage (const KitIndexEntry& entry);

private:
    // -------------------------------------------------------------------------
    // Constants
    // -------------------------------------------------------------------------
    static constexpr const char* kOfficialRepoUrl =
        "https://raw.githubusercontent.com/therecluse26/flam-drum-machine/main/repo/index.json";
    static constexpr const char* kSettingsKey = "repoUrls";

    // -------------------------------------------------------------------------
    // Settings helpers (match PluginEditor PropertiesFile pattern)
    // -------------------------------------------------------------------------
    static juce::PropertiesFile::Options settingsOptions();
    void loadSettings();
    void saveSettings();

    // -------------------------------------------------------------------------
    // Path helpers
    // -------------------------------------------------------------------------
    static juce::File defaultKitsRoot();
    juce::File coverCacheFile (const juce::String& key) const;
    /** Set variant.isInstalled / entry.isInstalled from what is on disk. */
    void       markInstalled  (std::vector<KitIndexEntry>& kits) const;

    // -------------------------------------------------------------------------
    // Listener dispatch (always posted to the message thread)
    // -------------------------------------------------------------------------
    void notifyRefreshed    ();
    void notifyFetchFailed  (const juce::String& url, const juce::String& error);
    void notifyProgress     (const juce::String& id, float progress);
    void notifyComplete     (const juce::String& id, const juce::File& yaml);
    void notifyFailed       (const juce::String& id, const juce::String& error);
    void notifyCoverReady   (const juce::String& id, const juce::Image& img);

    // -------------------------------------------------------------------------
    // State
    // -------------------------------------------------------------------------
    juce::StringArray repoUrls_;            // guarded by message-thread access
    const juce::File  kitsRoot_;

    mutable juce::ReadWriteLock kitsLock_;
    std::vector<KitIndexEntry>  kits_;

    std::atomic<double> preferredSampleRate_{0.0};

    std::mutex             inFlightLock_;
    std::set<juce::String> inFlight_;       // install dir names currently downloading

    juce::ListenerList<Listener> listeners_;  // message-thread only

    // Lifetime guard: set to false in destructor; callAsync lambdas check before
    // touching `this`.  Shared ownership keeps the atomic alive past destruction.
    std::shared_ptr<std::atomic<bool>> aliveFlag_{
        std::make_shared<std::atomic<bool>>(true)};

    std::atomic<bool> shuttingDown_{false};

    // Declared last so its destructor (which drains pending jobs) runs before
    // any other members are torn down.
    juce::ThreadPool threadPool_{2};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RepositoryManager)
};

} // namespace flam
