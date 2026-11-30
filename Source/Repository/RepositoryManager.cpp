// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "RepositoryManager.h"

namespace flam {

// =============================================================================
// Internal helpers
// =============================================================================

namespace {

/** Chunk size for streaming downloads. */
constexpr int kDownloadChunkBytes = 65536;
/** Minimum percentage-point change before a progress notification is posted. */
constexpr float kProgressThreshold = 0.01f;
/** Download cap when the index states no size: JUCE's ZipFile has no ZIP64
    support, so no larger archive can be installed (scripts/package_kit.py
    enforces the same ceiling). */
constexpr int64_t kMaxArchiveBytes = 0xFFFFFFFE;
/** Most an archive may unpack to: 8x the largest archive, far above what
    deflated WAV reaches; a zip bomb states (or inflates to) much more. */
constexpr int64_t kMaxUnpackedBytes = int64_t (32) << 30;
/** Largest cover image fetched; real covers are well under 1 MB. */
constexpr int64_t kMaxCoverBytes = 8 << 20;

/**
 * Append the body of `url` to `out`. Checks the HTTP status (any 2xx; local
 * file:// URLs have none) and, when `expectSize` > 0, the byte count. Stops
 * before writing past `expectSize` or past `limit` bytes in all (`done`).
 */
juce::Result fetchInto (const juce::String& url, juce::OutputStream& out, int64_t expectSize,
                        int64_t& done, int64_t total, int64_t limit,
                        const RepositoryManager::ProgressFn& progress,
                        const std::atomic<bool>& cancel)
{
    juce::URL juceUrl (url);
    int status = 0;
    auto opts = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                    .withConnectionTimeoutMs (30000)
                    .withNumRedirectsToFollow (5)      // GitHub release assets redirect to a CDN
                    .withStatusCode (&status);
    auto stream = juceUrl.createInputStream (opts);
    if (stream == nullptr)
        return juce::Result::fail ("Download failed: could not connect to " + url);
    if (! juceUrl.isLocalFile() && (status < 200 || status > 299))
        return juce::Result::fail ("Download failed: HTTP " + juce::String (status) + " for " + url);

    if (total == 0 && done == 0)
        total = stream->getTotalLength();   // single archive of unstated size (-1 = parts of unknown size)

    juce::HeapBlock<char> chunk (kDownloadChunkBytes);
    int64_t got = 0;
    while (! stream->isExhausted())
    {
        if (cancel.load())
            return juce::Result::fail ("Download cancelled");
        const auto n = stream->read (chunk.getData(), kDownloadChunkBytes);
        if (n <= 0)
            break;
        const bool overPart = expectSize > 0 && got + n > expectSize;
        if (overPart || done + n > limit)
            return juce::Result::fail ("Download is larger than its limit of "
                                       + juce::String (overPart ? expectSize : limit)
                                       + " bytes (the size the index states, else 4 GiB); refusing " + url);
        if (! out.write (chunk.getData(), (size_t) n))
            return juce::Result::fail ("Cannot write the download to disk (disk full?)");
        got  += n;
        done += n;
        if (total > 0 && progress)
            progress (juce::jlimit (0.0f, 1.0f, float ((double) done / (double) total)));
    }
    if (expectSize > 0 && got != expectSize)
        return juce::Result::fail ("Download truncated: got " + juce::String (got) + " of "
                                   + juce::String (expectSize) + " bytes from " + url);
    return juce::Result::ok();
}

/** Refuse archive entries that could land outside the install directory. */
juce::Result checkArchiveEntries (juce::ZipFile& zip)
{
    if (zip.getNumEntries() == 0)
        return juce::Result::fail ("Archive is empty or not a zip file");
    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        const auto* e = zip.getEntry (i);
        const auto name = e->filename.replaceCharacter ('\\', '/');
        if (e->isSymbolicLink)
            return juce::Result::fail ("Archive contains a symbolic link (" + name + "); refusing to install");
        if (name.startsWithChar ('/') || name.containsChar (':'))
            return juce::Result::fail ("Archive contains an absolute path (" + name + "); refusing to install");
        for (const auto& part : juce::StringArray::fromTokens (name, "/", ""))
            if (part == "..")
                return juce::Result::fail ("Archive contains a '..' path (" + name + "); refusing to install");
    }
    return juce::Result::ok();
}

/** Deletes the temporary download and staging folder however installVariant() exits. */
struct ScopedCleanup
{
    juce::File archive, staging;
    ~ScopedCleanup()
    {
        archive.deleteFile();
        staging.deleteRecursively();
    }
};

/** Tags of the installs running in this process, across every RepositoryManager
    (one per open editor): sweepWorkDir() never touches their work files. */
struct LiveInstalls
{
    std::mutex lock;
    std::set<juce::String> tags;

    static LiveInstalls& get() { static LiveInstalls l; return l; }
};

struct ScopedLiveTag
{
    const juce::String tag;
    explicit ScopedLiveTag (const juce::String& t) : tag (t)
    {
        const std::lock_guard<std::mutex> l (LiveInstalls::get().lock);
        LiveInstalls::get().tags.insert (tag);
    }
    ~ScopedLiveTag()
    {
        const std::lock_guard<std::mutex> l (LiveInstalls::get().lock);
        LiveInstalls::get().tags.erase (tag);
    }
};

/**
 * Tidy the work folder after a crash or a failed swap. Its entries are
 * <dir>-<tag>.zip (download), .new (staging) and .old (the install being
 * replaced). An .old whose <dir> is missing is put back (its replacement never
 * landed); one whose <dir> exists is deleted. A .zip or .new is deleted once
 * untouched for an hour: a running install writes its files continuously, so
 * an older one belongs to no install, while a younger one may be another
 * process's (other hosts and the standalone app share the kits root). Entries
 * of installs running in this process are never touched; unknown names neither.
 */
void sweepWorkDir (const juce::File& work, const juce::File& kitsRoot)
{
    const auto staleBefore = juce::Time::getCurrentTime() - juce::RelativeTime::hours (1.0);
    for (const auto& f : work.findChildFiles (juce::File::findFilesAndDirectories, false))
    {
        const auto ext  = f.getFileExtension();
        const auto stem = f.getFileNameWithoutExtension();
        const auto tag  = stem.getLastCharacters (32);
        if ((ext != ".zip" && ext != ".new" && ext != ".old") || stem.length() < 34 || stem[0] == '.'
            || stem[stem.length() - 33] != '-' || ! tag.containsOnly ("0123456789abcdef"))
            continue;
        {
            const std::lock_guard<std::mutex> l (LiveInstalls::get().lock);
            if (LiveInstalls::get().tags.count (tag) > 0)
                continue;
        }
        const auto finalDir = kitsRoot.getChildFile (stem.dropLastCharacters (33));
        if (ext == ".old")
        {
            if (! finalDir.exists())
                f.moveFileTo (finalDir);
            else
                f.deleteRecursively();
        }
        else if (f.getLastModificationTime() < staleBefore)
        {
            f.deleteRecursively();
        }
    }
}

const char* const kCancelledVerifying  = "Cancelled while verifying the download";
const char* const kCancelledExtracting = "Cancelled while extracting the kit";

/** Passes reads through until `cancel` is set, then reports the end of the stream,
    so a long consumer (SHA-256 over a multi-GB archive) stops at its next read. */
class CancellableInputStream final : public juce::InputStream
{
public:
    CancellableInputStream (juce::InputStream& source, const std::atomic<bool>& cancel,
                            const std::function<void (juce::int64)>* onRead = nullptr)
        : source_ (source), cancel_ (cancel), onRead_ (onRead) {}

    juce::int64 getTotalLength() override       { return source_.getTotalLength(); }
    bool isExhausted() override                 { return cancel_.load() || source_.isExhausted(); }
    int read (void* dest, int n) override
    {
        if (cancel_.load())
            return 0;
        const int got = source_.read (dest, n);
        if (got > 0 && onRead_ != nullptr && *onRead_)
            (*onRead_) (delivered_ += got);
        return got;
    }
    juce::int64 getPosition() override          { return source_.getPosition(); }
    bool setPosition (juce::int64 pos) override { return source_.setPosition (pos); }

private:
    juce::InputStream& source_;
    const std::atomic<bool>& cancel_;
    const std::function<void (juce::int64)>* onRead_;
    juce::int64 delivered_ = 0;
};

/** Hex SHA-256 of `length` bytes of `file` from `offset` (-1 = to the end), or an
    empty string if the file cannot be read or `cancel` was set part-way. `onRead`,
    if given and set, is told the bytes hashed so far after every read. */
juce::String sha256Of (const juce::File& file, int64_t offset, int64_t length, const std::atomic<bool>& cancel,
                       const std::function<void (juce::int64)>* onRead = nullptr)
{
    juce::FileInputStream fis (file);
    if (! fis.openedOk() || ! fis.setPosition (offset))
        return {};
    juce::BufferedInputStream buffered (fis, 1 << 20);   // juce::SHA256 reads 64 bytes at a time
    CancellableInputStream in (buffered, cancel, onRead);
    const auto hex = juce::SHA256 (in, length).toHexString();
    return cancel.load() ? juce::String() : hex;
}

/** Extract an archive that passed checkArchiveEntries() into `dir`, one entry at a
    time, polling `cancel` between chunks (a single sample can be hundreds of MB).
    `onFile`, if set, is called with each file once it is written. */
juce::Result extractArchive (juce::ZipFile& zip, const juce::File& dir, const std::atomic<bool>& cancel,
                             const std::function<void (const juce::File&)>& onFile)
{
    juce::HeapBlock<char> chunk (kDownloadChunkBytes);
    for (int i = 0; i < zip.getNumEntries(); ++i)
    {
        const auto* e = zip.getEntry (i);
        const auto name = e->filename.replaceCharacter ('\\', '/');
        if (name.isEmpty())
            continue;
        const auto target = dir.getChildFile (name);
        if (! target.isAChildOf (dir))
            return juce::Result::fail ("Archive entry " + name + " is outside the install directory");
        if (name.endsWithChar ('/'))
        {
            if (! target.createDirectory())
                return juce::Result::fail ("Cannot create " + target.getFullPathName());
            continue;
        }

        std::unique_ptr<juce::InputStream> in (zip.createStreamForEntry (i));
        if (in == nullptr)
            return juce::Result::fail ("Cannot read archive entry " + name);
        if (! target.getParentDirectory().createDirectory() || (target.exists() && ! target.deleteFile()))
            return juce::Result::fail ("Cannot write " + target.getFullPathName());
        juce::FileOutputStream out (target);
        if (! out.openedOk())
            return juce::Result::fail ("Cannot write " + target.getFullPathName());
        int64_t written = 0;
        for (;;)
        {
            if (cancel.load())
                return juce::Result::fail (kCancelledExtracting);
            const auto n = in->read (chunk.getData(), kDownloadChunkBytes);
            if (n <= 0)
                break;
            // The unpacked-size check trusts the stated sizes, so hold each entry to its own.
            written += n;
            if (written > e->uncompressedSize)
                return juce::Result::fail ("Archive entry " + name + " unpacks to more than its header states; "
                                           "refusing to install");
            if (! out.write (chunk.getData(), (size_t) n))
                return juce::Result::fail ("Cannot write " + target.getFullPathName() + " (disk full?)");
        }
        out.flush();
        if (out.getStatus().failed())
            return juce::Result::fail ("Cannot write " + target.getFullPathName() + ": " + out.getStatus().getErrorMessage());
        if (written != e->uncompressedSize)
            return juce::Result::fail ("Archive entry " + name + " is truncated or corrupt");
        if (onFile)
            onFile (target);
    }
    return juce::Result::ok();
}

} // namespace

// =============================================================================
// RepositoryManager
// =============================================================================

RepositoryManager::RepositoryManager()
    : RepositoryManager (juce::File())
{
}

RepositoryManager::RepositoryManager (const juce::File& kitsRoot)
    : kitsRoot_ (kitsRoot == juce::File() ? defaultKitsRoot() : kitsRoot)
{
    loadSettings();
}

RepositoryManager::~RepositoryManager()
{
    // Signal jobs to stop posting callbacks before draining the pool.
    aliveFlag_->store (false);
    shuttingDown_.store (true);
    // threadPool_ is destroyed last (declared last), its destructor waits for
    // all pending jobs.  We also call removeAllJobs() explicitly to honour the
    // 5-second timeout rather than blocking indefinitely.
    threadPool_.removeAllJobs (true, 5000);
}

// -------------------------------------------------------------------------
// Listener management
// -------------------------------------------------------------------------

void RepositoryManager::addListener (Listener* l)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    listeners_.add (l);
}

void RepositoryManager::removeListener (Listener* l)
{
    jassert (juce::MessageManager::getInstance()->isThisTheMessageThread());
    listeners_.remove (l);
}

// -------------------------------------------------------------------------
// Repo URL management
// -------------------------------------------------------------------------

void RepositoryManager::addRepo (const juce::String& url)
{
    if (url.isEmpty() || repoUrls_.contains (url))
        return;
    repoUrls_.add (url);
    saveSettings();
}

void RepositoryManager::removeRepo (const juce::String& url)
{
    if (!repoUrls_.contains (url))
        return;
    repoUrls_.removeString (url);
    saveSettings();
}

juce::StringArray RepositoryManager::getRepoUrls() const
{
    return repoUrls_;
}

// -------------------------------------------------------------------------
// Index refresh
// -------------------------------------------------------------------------

void RepositoryManager::refreshAllIndices()
{
    // Safe to call from any thread including the message thread: all network I/O
    // runs on the internal ThreadPool and this method returns immediately after
    // enqueuing the job.  Audio threads must never call this (violates RT
    // contract), but there is no cheap jassert for "not the audio thread" —
    // guard by convention instead.

    // Snapshot the URL list before handing off to the background thread.
    auto urls = repoUrls_;

    threadPool_.addJob ([this, urls]()
    {
        std::vector<KitIndexEntry> merged;

        for (const auto& url : urls)
        {
            if (shuttingDown_.load()) return;

            juce::URL juceUrl (url);
            auto opts = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                            .withConnectionTimeoutMs (10000);
            auto stream = juceUrl.createInputStream (opts);
            if (!stream)
            {
                notifyFetchFailed (url, "Could not connect (network error or 404)");
                continue;
            }

            auto json = stream->readEntireStreamAsString();
            if (json.isEmpty())
            {
                notifyFetchFailed (url, "Empty response from server");
                continue;
            }

            // Validate JSON before handing off to the kit parser.
            juce::var testParse;
            if (juce::JSON::parse (json, testParse).failed())
            {
                notifyFetchFailed (url, "Malformed JSON in index response");
                continue;
            }

            // Extract a display name from the URL (last path component before /index.json).
            auto repoName = juce::URL (url).getDomain();

            auto parsed = kitindex::parseIndex (json, repoName);
            for (const auto& w : parsed.warnings)
                DBG ("RepositoryManager: " << url << ": " << w);
            for (auto& k : parsed.kits)
            {
                // Ids are not namespaced per repository (they name install and cover
                // paths), so the first repository to list one keeps it; the official
                // repository is always first.
                if (kitindex::hasKitId (merged, k.id))
                {
                    DBG ("RepositoryManager: " << url << ": kit id '" << k.id
                                               << "' is already listed by another repository; skipped");
                    continue;
                }
                merged.push_back (std::move (k));
            }
        }

        if (shuttingDown_.load()) return;

        // Cross-reference with installed kits.
        markInstalled (merged);

        {
            juce::ScopedWriteLock lock (kitsLock_);
            kits_ = std::move (merged);
        }

        notifyRefreshed();
    });
}

std::vector<KitIndexEntry> RepositoryManager::getKits() const
{
    juce::ScopedReadLock lock (kitsLock_);
    return kits_;
}

juce::StringArray RepositoryManager::setIndexFromJson (const juce::String& json,
                                                       const juce::String& repoName)
{
    auto parsed = kitindex::parseIndex (json, repoName);
    markInstalled (parsed.kits);
    {
        juce::ScopedWriteLock lock (kitsLock_);
        kits_ = std::move (parsed.kits);
    }
    return parsed.warnings;
}

// -------------------------------------------------------------------------
// Kit download
// -------------------------------------------------------------------------

void RepositoryManager::downloadKit (const juce::String& kitId)
{
    // Default for existing call sites: the rate set by setPreferredSampleRate()
    // (none yet, so the kit's native-rate variant) in the publisher's default depth.
    downloadKit (kitId, preferredSampleRate_.load(), {});
}

void RepositoryManager::downloadKit (const juce::String& kitId, double preferredSampleRate,
                                     const juce::String& preferredDepth)
{
    // Find the entry to get the variants and their checksums.
    KitIndexEntry entry;
    {
        juce::ScopedReadLock lock (kitsLock_);
        for (const auto& k : kits_)
        {
            if (k.id == kitId)
            {
                entry = k;
                break;
            }
        }
    }

    if (entry.id.isEmpty())
    {
        notifyFailed (kitId, "Kit not found in index");
        return;
    }

    const int index = kitindex::selectVariant (entry, preferredSampleRate, preferredDepth);
    if (index < 0)
    {
        notifyFailed (kitId, "No download URL for kit: " + kitId);
        return;
    }
    const auto variant = entry.variants[(size_t) index];
    // Keyed ignoring case: on macOS and Windows "Kit@44100" and "kit@44100" are one directory.
    const auto flightKey = kitindex::installDirName (entry.id, variant).toLowerCase();

    {
        const std::lock_guard<std::mutex> lock (inFlightLock_);
        if (! inFlight_.insert (flightKey).second)
        {
            notifyFailed (kitId, "This kit variant is already downloading");
            return;
        }
    }

    threadPool_.addJob ([this, entry, variant, flightKey]()
    {
        const auto id = entry.id;
        float lastNotified = -1.0f;
        juce::File yamlFile;

        auto result = juce::Result::fail ("Download cancelled");
        if (! shuttingDown_.load())
            result = installVariant (entry, variant,
                                     [this, &lastNotified, id] (float p)
                                     {
                                         if (p - lastNotified >= kProgressThreshold)
                                         {
                                             lastNotified = p;
                                             notifyProgress (id, p);
                                         }
                                     },
                                     shuttingDown_, yamlFile);

        {
            const std::lock_guard<std::mutex> lock (inFlightLock_);
            inFlight_.erase (flightKey);
        }

        if (shuttingDown_.load())
            return;

        if (result.failed())
        {
            notifyFailed (id, result.getErrorMessage());
            return;
        }

        // Mark installed in the cached index.
        {
            juce::ScopedWriteLock lock (kitsLock_);
            for (auto& k : kits_)
            {
                if (k.id != id)
                    continue;
                k.isInstalled = true;
                for (auto& v : k.variants)
                    if (v.key() == variant.key())
                        v.isInstalled = true;
            }
        }

        notifyProgress (id, 1.0f);
        notifyComplete (id, yamlFile);
    });
}

juce::Result RepositoryManager::installVariant (const KitIndexEntry& entry, const KitVariant& variant,
                                                const ProgressFn& progress,
                                                const std::atomic<bool>& cancel,
                                                juce::File& kitYamlOut) const
{
    using namespace kitindex;

    if (! isSafePathComponent (entry.id))
        return juce::Result::fail ("Kit id '" + entry.id + "' is not a safe directory name");
    if (! variant.hasDownload())
        return juce::Result::fail ("No download URL for kit: " + entry.id);
    // An archive is extracted onto the user's disk, so it must be verifiable.
    if (! isSha256Hex (variant.checksumSha256))
        return juce::Result::fail ("The index lists no valid SHA-256 checksum for this download; "
                                   "refusing to install an unverified archive");

    const auto dirName = installDirName (entry.id, variant);
    const auto work    = kitsRoot_.getChildFile (".partial");   // same volume as the install
    if (! work.createDirectory())
        return juce::Result::fail ("Cannot create " + work.getFullPathName());

    const auto tag = juce::Uuid().toString();
    const ScopedLiveTag live (tag);   // outlives `cleanup`, so the tag is live until its files are gone
    sweepWorkDir (work, kitsRoot_);
    ScopedCleanup cleanup { work.getChildFile (dirName + "-" + tag + ".zip"),
                            work.getChildFile (dirName + "-" + tag + ".new") };
    const auto& archive = cleanup.archive;
    const auto& staging = cleanup.staging;

    // ---- Download (a split archive's parts are appended in order) ----
    auto parts = variant.parts;
    if (parts.empty())
        parts.push_back ({ variant.downloadUrl, variant.sizeBytes, {} });

    // Progress denominator: the stated archive size, else the sum of stated
    // part sizes, else (single archive only) the server's Content-Length.
    int64_t total = variant.sizeBytes;
    if (total <= 0 && parts.size() > 1)
    {
        total = 0;
        for (const auto& p : parts)
            total = (p.sizeBytes > 0 && total >= 0) ? total + p.sizeBytes : -1;
    }
    // Byte cap, so a hostile index cannot fill the disk before the checksum is checked.
    const int64_t limit = total > 0 ? total : kMaxArchiveBytes;
    if (limit > kMaxArchiveBytes)
        return juce::Result::fail ("The archive is over 4 GiB, which FlamKit cannot unpack (no ZIP64 support)");

    {
        juce::FileOutputStream out (archive);
        if (! out.openedOk())
            return juce::Result::fail ("Cannot create temp file for download");
        int64_t done = 0;
        for (const auto& p : parts)
        {
            auto r = fetchInto (p.url, out, p.sizeBytes, done, total, limit, progress, cancel);
            if (r.failed())
                return r;
        }
        out.flush();
        if (out.getStatus().failed())
            return juce::Result::fail ("Cannot write the download to disk: " + out.getStatus().getErrorMessage());
    }

    if (variant.sizeBytes > 0 && archive.getSize() != variant.sizeBytes)
        return juce::Result::fail ("Download size mismatch: expected " + juce::String (variant.sizeBytes)
                                   + " bytes, got " + juce::String (archive.getSize()));

    // ---- SHA-256 verification (mandatory; polls cancel, as hashing GBs takes a while) ----
    if (sha256Of (archive, 0, -1, cancel, &onBytesVerified) != variant.checksumSha256)
    {
        if (cancel.load())
            return juce::Result::fail (kCancelledVerifying);
        juce::String which;
        if (parts.size() > 1)
        {
            // Name the corrupt part(s) when the index lists per-part checksums.
            int64_t offset = 0;
            for (size_t i = 0; i < parts.size(); ++i)
            {
                const auto& p = parts[i];
                if (p.sizeBytes <= 0)
                    break;
                if (isSha256Hex (p.checksumSha256)
                    && sha256Of (archive, offset, p.sizeBytes, cancel) != p.checksumSha256)
                    which << " (part " << juce::String ((int) i + 1) << " of " << juce::String ((int) parts.size()) << ")";
                offset += p.sizeBytes;
            }
            if (cancel.load())
                return juce::Result::fail (kCancelledVerifying);
        }
        return juce::Result::fail ("SHA-256 mismatch: the download may be corrupt" + which);
    }

    // ---- Extract into staging, then move into place ----
    {
        juce::ZipFile zip (archive);
        auto r = checkArchiveEntries (zip);
        if (r.failed())
            return r;
        // Zip-bomb guard on the stated sizes; extractArchive() holds each entry to its own.
        int64_t unpacked = 0;
        for (int i = 0; i < zip.getNumEntries(); ++i)
            unpacked += zip.getEntry (i)->uncompressedSize;
        if (unpacked > kMaxUnpackedBytes)
            return juce::Result::fail ("The archive would unpack to " + juce::File::descriptionOfSizeInBytes (unpacked)
                                       + ", over the " + juce::File::descriptionOfSizeInBytes (kMaxUnpackedBytes)
                                       + " limit; refusing to install");
        const auto freeBytes = work.getBytesFreeOnVolume();   // 0 = unknown
        if (freeBytes > 0 && unpacked > freeBytes)
            return juce::Result::fail ("Not enough disk space: the kit unpacks to "
                                       + juce::File::descriptionOfSizeInBytes (unpacked) + " and "
                                       + juce::File::descriptionOfSizeInBytes (freeBytes) + " is free");
        if (! staging.createDirectory())
            return juce::Result::fail ("Cannot create " + staging.getFullPathName());
        r = extractArchive (zip, staging, cancel, onFileExtracted);
        if (r.failed())
            return r.getErrorMessage() == kCancelledExtracting
                       ? r : juce::Result::fail ("ZIP extraction failed: " + r.getErrorMessage());
    }
    archive.deleteFile();

    const auto yaml = findKitYaml (staging);
    if (! yaml.existsAsFile())
        return juce::Result::fail ("flamkit.yaml not found after extraction");

    InstalledVariant iv;
    iv.dir              = staging;
    iv.kitYaml          = yaml;
    iv.kitId            = entry.id;
    iv.kitName          = entry.name;
    iv.version          = entry.version;
    iv.sampleRate       = variant.sampleRate;
    iv.depth            = variant.depth;
    iv.nativeSampleRate = entry.nativeSampleRate;
    iv.isNative         = variant.isNative;
    iv.checksumSha256   = variant.checksumSha256;
    iv.sourceUrl        = variant.downloadUrl.isNotEmpty() ? variant.downloadUrl : variant.parts.front().url;
    iv.repoName         = entry.repoName;
    if (! staging.getChildFile (kInstallManifestName).replaceWithText (juce::JSON::toString (toVar (iv))))
        return juce::Result::fail ("Cannot write " + juce::String (kInstallManifestName));
    if (cancel.load())   // last point at which a cancel leaves the disk as it was
        return juce::Result::fail (kCancelledExtracting);

    const auto finalDir = kitsRoot_.getChildFile (dirName);
    const auto previous = work.getChildFile (dirName + "-" + tag + ".old");
    if (finalDir.exists() && ! finalDir.moveFileTo (previous))
        return juce::Result::fail ("Cannot replace the existing install at " + finalDir.getFullPathName());
    if (! staging.moveFileTo (finalDir))
    {
        // Put the previous install back, retrying for a while in case a virus
        // scanner or indexer holds it; failing that, the next sweep restores it.
        for (int attempt = 0; previous.exists() && ! previous.moveFileTo (finalDir) && attempt < 10; ++attempt)
            juce::Thread::sleep (100);
        if (previous.exists())
            return juce::Result::fail ("Cannot move the kit into " + finalDir.getFullPathName()
                                       + ", nor put the previous install back; it is kept at "
                                       + previous.getFullPathName() + " and restored by the next download");
        return juce::Result::fail ("Cannot move the kit into " + finalDir.getFullPathName());
    }
    previous.deleteRecursively();

    kitYamlOut = finalDir.getChildFile (yaml.getRelativePathFrom (staging));
    return juce::Result::ok();
}

std::vector<kitindex::InstalledVariant> RepositoryManager::getInstalledVariants (const juce::String& kitId) const
{
    return kitindex::scanInstalled (kitsRoot_, kitId);
}

// -------------------------------------------------------------------------
// Cover image
// -------------------------------------------------------------------------

void RepositoryManager::getCoverImage (const KitIndexEntry& entry)
{
    // Ids were validated by the index parser; re-check because the cache file name derives from it.
    if (! kitindex::isSafePathComponent (entry.id) || entry.coverImageUrl.isEmpty())
        return;

    const auto kitId  = entry.id;
    const auto imgUrl = entry.coverImageUrl;

    threadPool_.addJob ([this, kitId, imgUrl]()
    {
        if (shuttingDown_.load()) return;

        // Keyed by the image URL as well as the id: ids are not namespaced per
        // repository, and a kit that changes its cover gets the new one.
        auto cacheFile = coverCacheFile (kitId + "-" + juce::SHA256 (imgUrl.toUTF8()).toHexString().substring (0, 16));

        // Serve from disk cache if already downloaded.
        if (cacheFile.existsAsFile())
        {
            auto img = juce::ImageFileFormat::loadFrom (cacheFile);
            if (img.isValid())
            {
                notifyCoverReady (kitId, img);
                return;
            }
            // Cache file is corrupt — delete and re-fetch.
            cacheFile.deleteFile();
        }

        if (shuttingDown_.load()) return;

        juce::URL juceUrl (imgUrl);
        auto opts = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                        .withConnectionTimeoutMs (10000);
        auto stream = juceUrl.createInputStream (opts);
        if (!stream) return;

        // Read at most kMaxCoverBytes (+1 to detect more) before decoding: the URL
        // comes from a repository index, which may be hostile.
        juce::MemoryOutputStream data;
        if (data.writeFromInputStream (*stream, kMaxCoverBytes + 1) > kMaxCoverBytes || shuttingDown_.load())
            return;
        auto img = juce::ImageFileFormat::loadFrom (data.getData(), data.getDataSize());
        if (!img.isValid() || shuttingDown_.load()) return;

        // Write PNG to the covers cache directory. A second attempt covers a
        // concurrent cover job creating the same folders first (mkdir EEXIST).
        if (cacheFile.getParentDirectory().createDirectory().failed())
            cacheFile.getParentDirectory().createDirectory();
        juce::FileOutputStream fos (cacheFile);
        if (fos.openedOk())
        {
            juce::PNGImageFormat png;
            png.writeImageToStream (img, fos);
        }

        notifyCoverReady (kitId, img);
    });
}

// -------------------------------------------------------------------------
// Settings helpers
// -------------------------------------------------------------------------

juce::PropertiesFile::Options RepositoryManager::settingsOptions()
{
    juce::PropertiesFile::Options opts;
    opts.applicationName     = "FLAM";
    opts.filenameSuffix      = ".settings";
    opts.osxLibrarySubFolder = "Application Support";
   #if JUCE_LINUX || JUCE_BSD
    opts.folderName          = "~/.config";
   #else
    opts.folderName          = "";
   #endif
    return opts;
}

void RepositoryManager::loadSettings()
{
    juce::PropertiesFile props (settingsOptions());
    auto stored = props.getValue (kSettingsKey);

    repoUrls_.clear();

    if (stored.isNotEmpty())
    {
        repoUrls_ = juce::StringArray::fromTokens (stored, "|", "");
        repoUrls_.removeEmptyStrings();
    }

    // Official repo is always present, and always first.
    if (!repoUrls_.contains (kOfficialRepoUrl))
        repoUrls_.insert (0, kOfficialRepoUrl);
}

void RepositoryManager::saveSettings()
{
    juce::PropertiesFile props (settingsOptions());
    props.setValue (kSettingsKey, repoUrls_.joinIntoString ("|"));
    props.save();
}

// -------------------------------------------------------------------------
// Path helpers
// -------------------------------------------------------------------------

juce::File RepositoryManager::defaultKitsRoot()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
               .getChildFile ("FlamKit/kits");
}

juce::File RepositoryManager::coverCacheFile (const juce::String& key) const
{
    // <...>/FlamKit/kits -> <...>/FlamKit/cache/covers/<key>.png (key: "<id>-<url hash>")
    return kitsRoot_.getSiblingFile ("cache")
               .getChildFile ("covers")
               .getChildFile (key + ".png");
}

void RepositoryManager::markInstalled (std::vector<KitIndexEntry>& kits) const
{
    for (auto& entry : kits)
    {
        for (auto& v : entry.variants)
            v.isInstalled = kitindex::isVariantInstalled (kitsRoot_, entry.id, v);
        // Kit-level flag: some copy of this kit is on disk (any variant, or a
        // pre-variant install), which is what the browser's "Installed" shows.
        entry.isInstalled = ! kitindex::scanInstalled (kitsRoot_, entry.id).empty();
    }
}

// -------------------------------------------------------------------------
// Listener notification (always dispatched on the message thread)
// -------------------------------------------------------------------------

void RepositoryManager::notifyRefreshed()
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive]()
    {
        if (alive->load())
            listeners_.call ([] (Listener& l) { l.repositoryRefreshed(); });
    });
}

void RepositoryManager::notifyFetchFailed (const juce::String& url, const juce::String& error)
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive, url, error]()
    {
        if (alive->load())
            listeners_.call ([&] (Listener& l) { l.repositoryFetchFailed (url, error); });
    });
}

void RepositoryManager::notifyProgress (const juce::String& id, float progress)
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive, id, progress]()
    {
        if (alive->load())
            listeners_.call ([&] (Listener& l) { l.kitDownloadProgress (id, progress); });
    });
}

void RepositoryManager::notifyComplete (const juce::String& id, const juce::File& yaml)
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive, id, yaml]()
    {
        if (alive->load())
            listeners_.call ([&] (Listener& l) { l.kitDownloadComplete (id, yaml); });
    });
}

void RepositoryManager::notifyFailed (const juce::String& id, const juce::String& error)
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive, id, error]()
    {
        if (alive->load())
            listeners_.call ([&] (Listener& l) { l.kitDownloadFailed (id, error); });
    });
}

void RepositoryManager::notifyCoverReady (const juce::String& id, const juce::Image& img)
{
    auto alive = aliveFlag_;
    juce::MessageManager::callAsync ([this, alive, id, img]()
    {
        if (alive->load())
            listeners_.call ([&] (Listener& l) { l.coverImageReady (id, img); });
    });
}

} // namespace flam
