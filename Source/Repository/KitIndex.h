// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#pragma once

// Pure, network-free repository-index logic: parsing (index formatVersion 1 and
// 2), sample-rate variant selection, path-safety rules, the on-disk install
// layout and the per-install manifest. Header-only and juce_core-only so it can
// be unit-tested without a message loop, a network, or the GUI modules.
//
// Install layout (under <userAppData>/FlamKit/kits/):
//   <id>/                       pre-variant (legacy) install, unknown rate
//   <id>@<rate>[-<depth>]/      one variant, e.g. drskit@48000-full/
//     flamkit-install.json      which kit / rate / depth / checksum this is
//     <archive top folder>/flamkit.yaml ...
// Two rates of one kit therefore never overwrite each other, and every variant
// of a kit can be found again by its id prefix plus the manifest's kitId.

#include "KitIndexEntry.h"

#include <cmath>
#include <optional>

namespace flam::kitindex {

/** Highest index formatVersion this build understands completely. */
constexpr int kSupportedFormatVersion = 2;

/** File written at the root of every variant install directory. */
inline constexpr const char* kInstallManifestName = "flamkit-install.json";

// =============================================================================
// Safety rules for strings that become path components
// =============================================================================

/** Kit ids and depth labels end up in directory names: allow only a portable,
    traversal-free alphabet ([A-Za-z0-9._-], at most 64 chars, no leading '.'). */
inline bool isSafePathComponent (const juce::String& s)
{
    if (s.isEmpty() || s.length() > 64 || s.startsWithChar ('.'))
        return false;
    return s.containsOnly ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-");
}

inline bool isSha256Hex (const juce::String& s)
{
    return s.length() == 64 && s.containsOnly ("0123456789abcdef");
}

// =============================================================================
// Parsing
// =============================================================================

struct ParseResult
{
    int formatVersion{1};                 // as declared (missing = 1)
    std::vector<KitIndexEntry> kits;
    juce::StringArray warnings;           // skipped kits/variants and why
};

namespace detail {

inline juce::StringArray stringArray (const juce::var& v)
{
    juce::StringArray result;
    if (auto* arr = v.getArray())
        for (const auto& item : *arr)
            result.add (item.toString());
    return result;
}

inline int64_t toInt64 (const juce::var& v)
{
    if (v.isInt() || v.isInt64())
        return (int64_t) static_cast<juce::int64> (v);
    if (v.isDouble())
        return (int64_t) std::llround ((double) v);
    if (v.isString())
        return v.toString().getLargeIntValue();
    return 0;
}

inline int toRate (const juce::var& v)
{
    const auto r = toInt64 (v);
    return (r > 0 && r < 10'000'000) ? (int) r : 0;
}

inline std::optional<KitVariant> parseVariant (const juce::var& vv, const KitIndexEntry& kit,
                                               juce::StringArray& warnings)
{
    auto* o = vv.getDynamicObject();
    const auto where = "kit '" + kit.id + "': ";
    if (o == nullptr)
    {
        warnings.add (where + "variant is not an object; skipped");
        return std::nullopt;
    }

    KitVariant v;
    v.sampleRate      = toRate (o->getProperty ("sampleRate"));
    v.depth           = o->getProperty ("depth").toString().trim().toLowerCase();
    v.downloadUrl     = o->getProperty ("downloadUrl").toString().trim();
    v.sizeBytes       = toInt64 (o->getProperty ("sizeBytes"));
    v.checksumSha256  = o->getProperty ("checksumSha256").toString().trim().toLowerCase();
    v.derivedFromRate = toRate (o->getProperty ("derivedFrom"));

    if (auto* parts = o->getProperty ("parts").getArray())
    {
        for (const auto& pv : *parts)
        {
            KitVariant::Part part;
            if (auto* po = pv.getDynamicObject())
            {
                part.url            = po->getProperty ("url").toString().trim();
                part.sizeBytes      = toInt64 (po->getProperty ("sizeBytes"));
                part.checksumSha256 = po->getProperty ("checksumSha256").toString().trim().toLowerCase();
            }
            else
            {
                part.url = pv.toString().trim();   // a bare URL string is accepted too
            }
            if (part.url.isEmpty())
            {
                warnings.add (where + "variant has a part without a URL; skipped");
                return std::nullopt;
            }
            v.parts.push_back (part);
        }
    }

    if (v.sampleRate <= 0)
    {
        warnings.add (where + "variant without a valid sampleRate; skipped");
        return std::nullopt;
    }
    if (v.depth.isNotEmpty() && ! isSafePathComponent (v.depth))
    {
        warnings.add (where + "variant depth '" + v.depth + "' is not a safe label; skipped");
        return std::nullopt;
    }
    if (v.downloadUrl.isNotEmpty() && ! v.parts.empty())
    {
        warnings.add (where + "variant has both downloadUrl and parts; skipped");
        return std::nullopt;
    }
    if (! v.hasDownload())
    {
        warnings.add (where + "variant has no downloadUrl or parts; skipped");
        return std::nullopt;
    }

    const auto nativeVar = o->getProperty ("native");
    if (nativeVar.isBool())
        v.isNative = (bool) nativeVar;
    else
        v.isNative = v.derivedFromRate == 0 && kit.nativeSampleRate > 0
                     && v.sampleRate == kit.nativeSampleRate;
    return v;
}

} // namespace detail

/** True if `kits` lists `id`, ignoring case: ids name install directories, and
    the macOS and Windows file systems ignore case. */
inline bool hasKitId (const std::vector<KitIndexEntry>& kits, const juce::String& id)
{
    for (const auto& k : kits)
        if (k.id.equalsIgnoreCase (id))
            return true;
    return false;
}

/**
 * Parse a repository index. Accepts formatVersion 1 (one downloadUrl per kit)
 * and 2 (a "variants" array per kit). A newer formatVersion is parsed
 * best-effort: index changes are additive by contract, so known fields keep
 * their meaning and unknown ones are ignored. Kits with unsafe ids are skipped
 * (the id becomes a directory name), as is a repeat of an earlier id (ignoring case).
 */
inline ParseResult parseIndex (const juce::String& json, const juce::String& repoName)
{
    ParseResult res;
    juce::var parsed;
    if (juce::JSON::parse (json, parsed).failed())
    {
        res.warnings.add ("index is not valid JSON");
        return res;
    }
    auto* root = parsed.getDynamicObject();
    if (root == nullptr)
    {
        res.warnings.add ("index root is not an object");
        return res;
    }

    const auto fv = root->getProperty ("formatVersion");
    res.formatVersion = fv.isVoid() ? 1 : (int) detail::toInt64 (fv);
    if (res.formatVersion > kSupportedFormatVersion)
        res.warnings.add ("index formatVersion " + juce::String (res.formatVersion)
                          + " is newer than this build (" + juce::String (kSupportedFormatVersion)
                          + "); reading the fields it knows");

    auto* arr = root->getProperty ("kits").getArray();
    if (arr == nullptr)
        return res;

    for (const auto& kitVar : *arr)
    {
        auto* k = kitVar.getDynamicObject();
        if (k == nullptr)
            continue;

        KitIndexEntry entry;
        entry.id             = k->getProperty ("id").toString().trim();
        entry.name           = k->getProperty ("name").toString();
        entry.author         = k->getProperty ("author").toString();
        entry.version        = k->getProperty ("version").toString();
        entry.description    = k->getProperty ("description").toString();
        entry.license        = k->getProperty ("license").toString();
        entry.licenseUrl     = k->getProperty ("licenseUrl").toString();
        entry.downloadUrl    = k->getProperty ("downloadUrl").toString().trim();
        entry.coverImageUrl  = k->getProperty ("coverImageUrl").toString();
        entry.sizeBytes      = detail::toInt64 (k->getProperty ("sizeBytes"));
        entry.drumPieceCount = (int) detail::toInt64 (k->getProperty ("drumPieceCount"));
        entry.sampleCount    = (int) detail::toInt64 (k->getProperty ("sampleCount"));
        entry.checksumSha256 = k->getProperty ("checksumSha256").toString().trim().toLowerCase();
        entry.tags           = detail::stringArray (k->getProperty ("tags"));
        entry.channels       = detail::stringArray (k->getProperty ("channels"));
        entry.repoName       = repoName;

        entry.nativeSampleRate = detail::toRate (k->getProperty ("nativeSampleRate"));
        if (entry.nativeSampleRate == 0)   // the pre-variant spec's informational key
            entry.nativeSampleRate = detail::toRate (k->getProperty ("sampleRate"));

        if (entry.id.isEmpty())
            continue;
        if (! isSafePathComponent (entry.id))
        {
            res.warnings.add ("kit id '" + entry.id + "' is not a safe directory name; skipped");
            continue;
        }
        if (hasKitId (res.kits, entry.id))
        {
            res.warnings.add ("kit id '" + entry.id + "' is listed twice (ids ignore case); skipped");
            continue;
        }

        if (auto* vars = k->getProperty ("variants").getArray())
        {
            for (const auto& vv : *vars)
            {
                auto v = detail::parseVariant (vv, entry, res.warnings);
                if (! v)
                    continue;
                if (entry.findVariant (v->key()) != nullptr)
                {
                    res.warnings.add ("kit '" + entry.id + "': duplicate variant " + v->key() + "; skipped");
                    continue;
                }
                entry.variants.push_back (std::move (*v));
            }
        }

        // Pre-variant entry (or one whose variants were all unusable): the
        // top-level archive is the single, native variant.
        if (entry.variants.empty() && entry.downloadUrl.isNotEmpty())
        {
            KitVariant legacy;
            legacy.sampleRate     = entry.nativeSampleRate;
            legacy.downloadUrl    = entry.downloadUrl;
            legacy.sizeBytes      = entry.sizeBytes;
            legacy.checksumSha256 = entry.checksumSha256;
            legacy.isNative       = true;
            legacy.isLegacy       = true;
            entry.variants.push_back (legacy);
        }

        res.kits.push_back (std::move (entry));
    }
    return res;
}

// =============================================================================
// Variant selection
// =============================================================================

/**
 * Pick the variant to download for a session running at `preferredSampleRate`
 * (<= 0 means "no preference").
 *
 * Tiers, first non-empty wins: (1) exact rate match, (2) the kit's native
 * rate, (3) anything listed. Within a tier a variant whose depth equals
 * `preferredDepth` wins; otherwise index order decides, so the publisher lists
 * the default depth (e.g. lite) first. Rate beats depth on purpose: a matching
 * rate avoids run-time conversion on every voice.
 *
 * Returns the index into entry.variants, or -1 if nothing is downloadable.
 */
inline int selectVariant (const KitIndexEntry& entry, double preferredSampleRate,
                          const juce::String& preferredDepth = {})
{
    const int wantRate = preferredSampleRate > 0.0 ? (int) std::lround (preferredSampleRate) : 0;
    const auto wantDepth = preferredDepth.trim().toLowerCase();

    auto pick = [&] (auto&& inTier) -> int
    {
        int first = -1;
        for (int i = 0; i < (int) entry.variants.size(); ++i)
        {
            const auto& v = entry.variants[(size_t) i];
            if (! v.hasDownload() || ! inTier (v))
                continue;
            if (wantDepth.isNotEmpty() && v.depth == wantDepth)
                return i;
            if (first < 0)
                first = i;
        }
        return first;
    };

    if (wantRate > 0)
        if (auto i = pick ([&] (const KitVariant& v) { return v.sampleRate == wantRate; }); i >= 0)
            return i;
    if (auto i = pick ([] (const KitVariant& v) { return v.isNative; }); i >= 0)
        return i;
    return pick ([] (const KitVariant&) { return true; });
}

// =============================================================================
// Install layout and manifest
// =============================================================================

/** Directory name (below the kits root) a variant installs into. */
inline juce::String installDirName (const juce::String& kitId, const KitVariant& v)
{
    const auto key = v.key();
    return key.isEmpty() ? kitId : kitId + "@" + key;
}

/** The kit file of an install: flamkit.yaml at the root, else the shallowest one below. */
inline juce::File findKitYaml (const juce::File& dir)
{
    auto direct = dir.getChildFile ("flamkit.yaml");
    if (direct.existsAsFile())
        return direct;
    juce::File best;
    int bestDepth = 1 << 30;
    for (const auto& entry : juce::RangedDirectoryIterator (dir, true, "flamkit.yaml",
                                                            juce::File::findFiles))
    {
        const auto f = entry.getFile();
        const int depth = f.getRelativePathFrom (dir).retainCharacters ("/\\").length();
        if (depth < bestDepth)
        {
            best = f;
            bestDepth = depth;
        }
    }
    return best;
}

/** What flamkit-install.json records about one installed variant. */
struct InstalledVariant
{
    juce::File   dir;                // install directory
    juce::File   kitYaml;            // the kit file to load
    juce::String kitId, kitName, version, depth, checksumSha256, sourceUrl, repoName;
    int          sampleRate{0};      // 0 = unknown (legacy install without a manifest)
    int          nativeSampleRate{0};
    bool         isNative{false};
    bool         hasManifest{false};
};

inline juce::var toVar (const InstalledVariant& iv)
{
    auto* o = new juce::DynamicObject();
    o->setProperty ("kind", "flamkit-install");
    o->setProperty ("schema", 1);
    o->setProperty ("kitId", iv.kitId);
    o->setProperty ("kitName", iv.kitName);
    o->setProperty ("version", iv.version);
    o->setProperty ("sampleRate", iv.sampleRate);
    o->setProperty ("depth", iv.depth);
    o->setProperty ("nativeSampleRate", iv.nativeSampleRate);
    o->setProperty ("isNative", iv.isNative);
    o->setProperty ("checksumSha256", iv.checksumSha256);
    o->setProperty ("sourceUrl", iv.sourceUrl);
    o->setProperty ("repoName", iv.repoName);
    o->setProperty ("kitFile", iv.kitYaml.getRelativePathFrom (iv.dir).replaceCharacter ('\\', '/'));
    o->setProperty ("installedAt", juce::Time::getCurrentTime().toISO8601 (true));
    return juce::var (o);
}

/** Read an install directory. Without a manifest (pre-variant installs) the
    kit file is still located, but rate and depth are unknown. */
inline std::optional<InstalledVariant> readInstall (const juce::File& dir)
{
    if (! dir.isDirectory())
        return std::nullopt;

    InstalledVariant iv;
    iv.dir = dir;
    const auto manifest = dir.getChildFile (kInstallManifestName);
    juce::var parsed;
    if (manifest.existsAsFile() && juce::JSON::parse (manifest.loadFileAsString(), parsed).wasOk()
        && parsed.getDynamicObject() != nullptr
        && parsed["kind"].toString() == "flamkit-install")
    {
        iv.hasManifest      = true;
        iv.kitId            = parsed["kitId"].toString();
        iv.kitName          = parsed["kitName"].toString();
        iv.version          = parsed["version"].toString();
        iv.sampleRate       = detail::toRate (parsed["sampleRate"]);
        iv.depth            = parsed["depth"].toString();
        iv.nativeSampleRate = detail::toRate (parsed["nativeSampleRate"]);
        iv.isNative         = (bool) parsed["isNative"];
        iv.checksumSha256   = parsed["checksumSha256"].toString();
        iv.sourceUrl        = parsed["sourceUrl"].toString();
        iv.repoName         = parsed["repoName"].toString();
        const auto rel = parsed["kitFile"].toString();
        if (rel.isNotEmpty() && ! rel.contains ("..") && ! juce::File::isAbsolutePath (rel))
            iv.kitYaml = dir.getChildFile (rel);
    }
    else
    {
        iv.kitId = dir.getFileName().upToFirstOccurrenceOf ("@", false, false);
    }
    if (! iv.kitYaml.existsAsFile())
        iv.kitYaml = findKitYaml (dir);
    if (! iv.kitYaml.existsAsFile())
        return std::nullopt;
    return iv;
}

/** Every installed variant of `kitId` below `kitsRoot` (legacy install first, then by name). */
inline std::vector<InstalledVariant> scanInstalled (const juce::File& kitsRoot, const juce::String& kitId)
{
    std::vector<InstalledVariant> out;
    if (! isSafePathComponent (kitId) || ! kitsRoot.isDirectory())
        return out;
    auto dirs = kitsRoot.findChildFiles (juce::File::findDirectories, false, kitId + "*");
    dirs.sort();
    for (const auto& d : dirs)
    {
        const auto name = d.getFileName();
        if (name != kitId && ! name.startsWith (kitId + "@"))
            continue;
        if (auto iv = readInstall (d); iv && (! iv->hasManifest || iv->kitId == kitId))
            out.push_back (*iv);
    }
    return out;
}

/** Is this exact variant installed (its directory holds a matching manifest and kit file)? */
inline bool isVariantInstalled (const juce::File& kitsRoot, const juce::String& kitId, const KitVariant& v)
{
    auto iv = readInstall (kitsRoot.getChildFile (installDirName (kitId, v)));
    if (! iv)
        return false;
    if (v.isLegacy)
        return true;   // the pre-variant directory: any kit file there counts, as before
    return iv->hasManifest && iv->kitId == kitId && iv->sampleRate == v.sampleRate
           && iv->depth == v.depth;
}

} // namespace flam::kitindex
