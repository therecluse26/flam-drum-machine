// repository_variants_test.cpp
// Repository index: formatVersion 1/2 parsing, sample-rate variant selection,
// path safety, and end-to-end installs (single and split archives) from
// file:// URLs into a temporary kits root. No network.

#include <catch2/catch_test_macros.hpp>

#include "Repository/KitIndex.h"
#include "Repository/RepositoryManager.h"

#include <juce_cryptography/juce_cryptography.h>

using namespace flam;

namespace {

const juce::String kSha = juce::String::repeatedString ("a", 64);   // well-formed placeholder checksum

juce::String v1Index()
{
    return R"({
      "name": "Old repo",
      "kits": [
        { "id": "oldkit", "name": "Old Kit", "version": "1.0",
          "downloadUrl": "https://example.invalid/old.zip",
          "sizeBytes": 1234, "checksumSha256": "AABBCC", "license": "CC0" }
      ]
    })";
}

juce::String v2Index()
{
    return R"({
      "formatVersion": 2,
      "kits": [
        { "id": "drskit", "name": "DRSKit", "version": "2.1", "nativeSampleRate": 44100,
          "downloadUrl": "https://example.invalid/DRSKit-2.1-lite.zip",
          "sizeBytes": 724430780, "checksumSha256": ")" + kSha + R"(",
          "variants": [
            { "sampleRate": 44100, "depth": "lite", "downloadUrl": "https://example.invalid/DRSKit-2.1-lite.zip",
              "sizeBytes": 724430780, "checksumSha256": ")" + kSha + R"(" },
            { "sampleRate": 44100, "depth": "full", "downloadUrl": "https://example.invalid/DRSKit-2.1-full.zip",
              "sizeBytes": 1863377980, "checksumSha256": ")" + kSha + R"(" },
            { "sampleRate": 48000, "depth": "lite", "derivedFrom": 44100,
              "downloadUrl": "https://example.invalid/DRSKit-2.1-48k-lite.zip",
              "sizeBytes": 1073098058, "checksumSha256": ")" + kSha + R"(" },
            { "sampleRate": 48000, "depth": "full", "derivedFrom": 44100,
              "parts": [ { "url": "https://example.invalid/DRSKit-2.1-48k-full.zip.00.part", "sizeBytes": 1992294400 },
                         { "url": "https://example.invalid/DRSKit-2.1-48k-full.zip.01.part", "sizeBytes": 729317761 } ],
              "sizeBytes": 2721612161, "checksumSha256": ")" + kSha + R"(" }
          ] }
      ]
    })";
}

KitVariant makeVariant (int rate, const char* depth, bool native)
{
    KitVariant v;
    v.sampleRate  = rate;
    v.depth       = depth;
    v.downloadUrl = "https://example.invalid/x.zip";
    v.isNative    = native;
    return v;
}

/** A temporary kits root plus a staging area for test archives. */
struct TempRoot
{
    juce::File dir = juce::File::getSpecialLocation (juce::File::tempDirectory)
                         .getNonexistentChildFile ("flam-repo-test", "");
    TempRoot()  { dir.createDirectory(); }
    ~TempRoot() { dir.deleteRecursively(); }
    juce::File kits() const  { return dir.getChildFile ("kits"); }
    juce::File assets() const { return dir.getChildFile ("assets"); }
};

/** Write a kit zip (one top-level folder, like the release archives) and return it. */
juce::File makeKitZip (const juce::File& assets, const juce::String& name, const juce::String& folder,
                       const juce::String& marker, const juce::String& extraEntryPath = {})
{
    assets.createDirectory();
    auto src = assets.getChildFile (name + "-src");
    src.createDirectory();
    auto yaml = src.getChildFile ("flamkit.yaml");
    yaml.replaceWithText ("name: \"Test Kit\"\nsampleRate: " + marker + "\npieces: []\n");
    auto wav = src.getChildFile ("a.wav");
    juce::MemoryBlock noise;
    juce::Random rng (42);
    for (int i = 0; i < 300000; ++i)   // big enough that a 3-way split has real parts
    {
        const auto b = (uint8_t) rng.nextInt (256);
        noise.append (&b, 1);
    }
    wav.replaceWithData (noise.getData(), noise.getSize());

    juce::ZipFile::Builder builder;
    builder.addFile (yaml, 6, folder + "/flamkit.yaml");
    builder.addFile (wav, 0, folder + "/samples/a.wav");
    if (extraEntryPath.isNotEmpty())
        builder.addFile (yaml, 6, extraEntryPath);

    auto zip = assets.getChildFile (name + ".zip");
    zip.deleteFile();
    {
        juce::FileOutputStream out (zip);
        REQUIRE (out.openedOk());
        REQUIRE (builder.writeToStream (out, nullptr));
    }
    return zip;
}

juce::String sha256Of (const juce::File& f) { return juce::SHA256 (f).toHexString(); }

juce::String fileUrl (const juce::File& f) { return juce::URL (f).toString (false); }

/** Split `zip` into n roughly equal parts named <zip>.NN.part. */
std::vector<juce::File> splitFile (const juce::File& zip, int n)
{
    juce::MemoryBlock all;
    REQUIRE (zip.loadFileAsData (all));
    std::vector<juce::File> parts;
    const size_t step = all.getSize() / (size_t) n + 1;
    for (int i = 0; i < n; ++i)
    {
        const size_t start = (size_t) i * step;
        const size_t len   = std::min (step, all.getSize() - start);
        auto part = zip.getSiblingFile (zip.getFileName() + juce::String::formatted (".%02d.part", i));
        part.replaceWithData (static_cast<const char*> (all.getData()) + start, len);
        parts.push_back (part);
    }
    return parts;
}

/** RepositoryManager's settings (a juce::PropertiesFile) use JUCE's timer
    thread, which expects an event system; the plugin always has one, the
    Catch2 main does not. */
struct ScopedMessageManager
{
    ScopedMessageManager()  { juce::MessageManager::getInstance(); }
    ~ScopedMessageManager()
    {
        juce::DeletedAtShutdown::deleteAll();
        juce::MessageManager::deleteInstance();
    }
};

juce::Result install (RepositoryManager& mgr, const KitIndexEntry& entry, const KitVariant& v,
                      juce::File& yamlOut)
{
    std::atomic<bool> cancel { false };
    return mgr.installVariant (entry, v, nullptr, cancel, yamlOut);
}

} // namespace

// =============================================================================
// Parsing
// =============================================================================

TEST_CASE ("index v1: a single downloadUrl becomes one legacy native variant", "[repository]")
{
    auto res = kitindex::parseIndex (v1Index(), "example");
    CHECK (res.formatVersion == 1);
    REQUIRE (res.kits.size() == 1);
    const auto& k = res.kits[0];
    CHECK (k.id == "oldkit");
    CHECK (k.downloadUrl == "https://example.invalid/old.zip");
    CHECK (k.checksumSha256 == "aabbcc");                    // lower-cased as before
    REQUIRE (k.variants.size() == 1);
    const auto& v = k.variants[0];
    CHECK (v.isLegacy);
    CHECK (v.isNative);
    CHECK (v.sampleRate == 0);
    CHECK (v.downloadUrl == k.downloadUrl);
    CHECK (v.sizeBytes == 1234);
    CHECK (v.key().isEmpty());
    CHECK (kitindex::installDirName (k.id, v) == "oldkit");  // same folder as before variants
    CHECK (kitindex::selectVariant (k, 48000.0) == 0);
}

TEST_CASE ("index v2: variants with rates, depths, split parts and native flags", "[repository]")
{
    auto res = kitindex::parseIndex (v2Index(), "official");
    CHECK (res.formatVersion == 2);
    CHECK (res.warnings.isEmpty());
    REQUIRE (res.kits.size() == 1);
    const auto& k = res.kits[0];
    CHECK (k.nativeSampleRate == 44100);
    REQUIRE (k.variants.size() == 4);                        // legacy fields are not duplicated

    CHECK (k.variants[0].key() == "44100-lite");
    CHECK (k.variants[0].isNative);
    CHECK (k.variants[1].isNative);
    CHECK_FALSE (k.variants[2].isNative);
    CHECK (k.variants[2].derivedFromRate == 44100);

    const auto& split = k.variants[3];
    CHECK (split.key() == "48000-full");
    CHECK (split.downloadUrl.isEmpty());
    REQUIRE (split.parts.size() == 2);
    CHECK (split.parts[1].sizeBytes == 729317761);
    CHECK (split.sizeBytes == 2721612161LL);                 // > 2^31: int64 survives parsing
    CHECK (kitindex::installDirName (k.id, split) == "drskit@48000-full");
}

TEST_CASE ("index formatVersion: missing means 1, newer is read best-effort", "[repository]")
{
    auto newer = kitindex::parseIndex (R"({ "formatVersion": 3, "kits": [
        { "id": "k", "futureField": { "x": 1 },
          "variants": [ { "sampleRate": 48000, "depth": "full", "downloadUrl": "u", "newKey": true } ] } ] })",
        "r");
    CHECK (newer.formatVersion == 3);
    CHECK (newer.warnings.size() == 1);
    REQUIRE (newer.kits.size() == 1);
    CHECK (newer.kits[0].variants.size() == 1);

    CHECK (kitindex::parseIndex (R"({ "kits": [] })", "r").formatVersion == 1);
    CHECK (kitindex::parseIndex ("not json", "r").kits.empty());
}

TEST_CASE ("index parsing rejects unsafe ids and malformed variants", "[repository]")
{
    auto res = kitindex::parseIndex (R"({ "formatVersion": 2, "kits": [
        { "id": "../../evil",  "downloadUrl": "u" },
        { "id": "a/b",         "downloadUrl": "u" },
        { "id": ".hidden",     "downloadUrl": "u" },
        { "id": "ok", "nativeSampleRate": 44100, "variants": [
            { "sampleRate": 48000, "depth": "../x", "downloadUrl": "u" },
            { "depth": "full", "downloadUrl": "u" },
            { "sampleRate": 48000, "depth": "full" },
            { "sampleRate": 48000, "depth": "full", "downloadUrl": "u", "parts": [ "p" ] },
            { "sampleRate": 44100, "depth": "Lite", "downloadUrl": "u1" },
            { "sampleRate": 44100, "depth": "lite", "downloadUrl": "u2" } ] } ] })",
        "r");
    REQUIRE (res.kits.size() == 1);
    CHECK (res.kits[0].id == "ok");
    REQUIRE (res.kits[0].variants.size() == 1);               // only the first 44100-lite
    CHECK (res.kits[0].variants[0].downloadUrl == "u1");
    CHECK (res.kits[0].variants[0].depth == "lite");           // labels are lower-cased
    CHECK (res.warnings.size() == 8);

    CHECK (kitindex::isSafePathComponent ("drskit"));
    CHECK (kitindex::isSafePathComponent ("Kit_2.1-x"));
    CHECK_FALSE (kitindex::isSafePathComponent (".."));
    CHECK_FALSE (kitindex::isSafePathComponent ("a\\b"));
    CHECK_FALSE (kitindex::isSafePathComponent ("C:"));
    CHECK_FALSE (kitindex::isSafePathComponent (""));
}

TEST_CASE ("index v2 with no usable variants falls back to the legacy archive", "[repository]")
{
    auto res = kitindex::parseIndex (R"({ "formatVersion": 2, "kits": [
        { "id": "k", "nativeSampleRate": 48000, "downloadUrl": "legacy.zip",
          "variants": [ { "sampleRate": 0, "downloadUrl": "bad" } ] } ] })", "r");
    REQUIRE (res.kits.size() == 1);
    REQUIRE (res.kits[0].variants.size() == 1);
    CHECK (res.kits[0].variants[0].isLegacy);
    CHECK (res.kits[0].variants[0].sampleRate == 48000);
}

// =============================================================================
// Selection
// =============================================================================

TEST_CASE ("variant selection: exact rate, then native, then first listed", "[repository]")
{
    auto kit = kitindex::parseIndex (v2Index(), "r").kits.at (0);

    CHECK (kitindex::selectVariant (kit, 48000.0) == 2);              // 48k, publisher order: lite first
    CHECK (kitindex::selectVariant (kit, 48000.0, "full") == 3);
    CHECK (kitindex::selectVariant (kit, 47999.6, "FULL") == 3);      // rounded, case-insensitive
    CHECK (kitindex::selectVariant (kit, 44100.0) == 0);
    CHECK (kitindex::selectVariant (kit, 44100.0, "full") == 1);
    CHECK (kitindex::selectVariant (kit, 96000.0) == 0);              // no 96k: native
    CHECK (kitindex::selectVariant (kit, 96000.0, "full") == 1);      // native, wanted depth
    CHECK (kitindex::selectVariant (kit, 0.0) == 0);                  // no preference: native
    CHECK (kitindex::selectVariant (kit, 48000.0, "huge") == 2);      // unknown depth: order

    // Rate beats depth: only a 48k lite exists, the native one is full.
    KitIndexEntry e;
    e.variants = { makeVariant (44100, "full", true), makeVariant (48000, "lite", false) };
    CHECK (kitindex::selectVariant (e, 48000.0, "full") == 1);

    // Nothing marked native and no rate match: the first downloadable one.
    KitIndexEntry n;
    n.variants = { makeVariant (88200, "full", false), makeVariant (96000, "full", false) };
    n.variants[0].downloadUrl = {};
    CHECK (kitindex::selectVariant (n, 44100.0) == 1);

    KitIndexEntry none;
    CHECK (kitindex::selectVariant (none, 48000.0) == -1);
}

// =============================================================================
// Install (file:// URLs, temporary kits root)
// =============================================================================

TEST_CASE ("two rates of one kit install side by side and can be related", "[repository][install]")
{
    ScopedMessageManager mm;
    TempRoot tmp;
    RepositoryManager mgr (tmp.kits());
    CHECK (mgr.getKitsRoot() == tmp.kits());

    auto zip44 = makeKitZip (tmp.assets(), "Kit-1.0", "Kit", "44100");
    auto zip48 = makeKitZip (tmp.assets(), "Kit-1.0-48k", "Kit-48k", "48000");
    auto sha48 = sha256Of (zip48);
    auto size48 = zip48.getSize();
    auto parts = splitFile (zip48, 3);
    zip48.deleteFile();                                    // only the parts are "published"

    juce::String partsJson;
    for (const auto& p : parts)
        partsJson << (partsJson.isEmpty() ? "" : ",") << "{ \"url\": \"" << fileUrl (p)
                  << "\", \"sizeBytes\": " << juce::String (p.getSize())
                  << ", \"checksumSha256\": \"" << sha256Of (p) << "\" }";

    const juce::String index = R"({ "formatVersion": 2, "kits": [ { "id": "testkit", "name": "Test Kit",
        "version": "1.0", "nativeSampleRate": 44100, "variants": [
        { "sampleRate": 44100, "depth": "full", "downloadUrl": ")" + fileUrl (zip44)
        + R"(", "sizeBytes": )" + juce::String (zip44.getSize()) + R"(, "checksumSha256": ")" + sha256Of (zip44)
        + R"(" },
        { "sampleRate": 48000, "depth": "full", "parts": [ )" + partsJson + R"( ],
          "sizeBytes": )" + juce::String (size48) + R"(, "checksumSha256": ")" + sha48 + R"(" } ] } ] })";

    auto warnings = mgr.setIndexFromJson (index, "local");
    CHECK (warnings.isEmpty());
    auto kit = mgr.getKits().at (0);
    CHECK_FALSE (kit.isInstalled);

    juce::File yaml44, yaml48;
    auto r44 = install (mgr, kit, kit.variants[0], yaml44);
    INFO (r44.getErrorMessage());
    REQUIRE (r44.wasOk());
    auto r48 = install (mgr, kit, kit.variants[(size_t) kitindex::selectVariant (kit, 48000.0)], yaml48);
    INFO (r48.getErrorMessage());
    REQUIRE (r48.wasOk());

    CHECK (yaml44 == tmp.kits().getChildFile ("testkit@44100-full/Kit/flamkit.yaml"));
    CHECK (yaml48 == tmp.kits().getChildFile ("testkit@48000-full/Kit-48k/flamkit.yaml"));
    CHECK (yaml44.loadFileAsString().contains ("sampleRate: 44100"));
    CHECK (yaml48.loadFileAsString().contains ("sampleRate: 48000"));
    CHECK_FALSE (tmp.kits().getChildFile (".partial").findChildFiles (juce::File::findFilesAndDirectories, false).size() > 0);

    auto installed = mgr.getInstalledVariants ("testkit");
    REQUIRE (installed.size() == 2);
    CHECK (installed[0].sampleRate == 44100);
    CHECK (installed[0].isNative);
    CHECK (installed[1].sampleRate == 48000);
    CHECK_FALSE (installed[1].isNative);
    CHECK (installed[1].nativeSampleRate == 44100);       // relates the variant to its master
    CHECK (installed[1].checksumSha256 == sha48);
    CHECK (installed[1].kitYaml == yaml48);

    mgr.setIndexFromJson (index, "local");                 // re-cross-reference from disk
    kit = mgr.getKits().at (0);
    CHECK (kit.isInstalled);
    CHECK (kit.variants[0].isInstalled);
    CHECK (kit.variants[1].isInstalled);

    // Reinstalling replaces the directory in place.
    juce::File again;
    REQUIRE (install (mgr, kit, kit.variants[0], again).wasOk());
    CHECK (again == yaml44);
    CHECK (mgr.getInstalledVariants ("testkit").size() == 2);
}

TEST_CASE ("installs refuse unverifiable, corrupt, truncated or unsafe archives", "[repository][install]")
{
    ScopedMessageManager mm;
    TempRoot tmp;
    RepositoryManager mgr (tmp.kits());
    auto zip = makeKitZip (tmp.assets(), "Kit", "Kit", "44100");

    KitIndexEntry entry;
    entry.id = "k";
    KitVariant v = makeVariant (44100, "full", true);
    v.downloadUrl = fileUrl (zip);
    juce::File yaml;

    SECTION ("missing checksum")
    {
        auto r = install (mgr, entry, v, yaml);
        CHECK (r.failed());
        CHECK (r.getErrorMessage().contains ("SHA-256"));
    }
    SECTION ("wrong checksum")
    {
        v.checksumSha256 = kSha;
        auto r = install (mgr, entry, v, yaml);
        CHECK (r.failed());
        CHECK (r.getErrorMessage().contains ("mismatch"));
    }
    SECTION ("wrong size")
    {
        v.checksumSha256 = sha256Of (zip);
        v.sizeBytes = zip.getSize() + 1;
        auto r = install (mgr, entry, v, yaml);
        CHECK (r.failed());
    }
    SECTION ("missing file")
    {
        v.checksumSha256 = sha256Of (zip);
        v.downloadUrl = fileUrl (tmp.assets().getChildFile ("nope.zip"));
        CHECK (install (mgr, entry, v, yaml).failed());
    }
    SECTION ("corrupt part is named")
    {
        auto sha = sha256Of (zip);
        auto parts = splitFile (zip, 2);
        v.downloadUrl = {};
        v.checksumSha256 = sha;
        for (const auto& p : parts)
            v.parts.push_back ({ fileUrl (p), p.getSize(), sha256Of (p) });
        parts[1].appendText ("x");                       // corrupt the second part, keep its stated size check off
        v.parts[1].sizeBytes = parts[1].getSize();
        auto r = install (mgr, entry, v, yaml);
        CHECK (r.failed());
        CHECK (r.getErrorMessage().contains ("part 2 of 2"));
    }
    SECTION ("path traversal entry")
    {
        auto evil = makeKitZip (tmp.assets(), "Evil", "Kit", "44100", "Kit/../../escape.txt");
        v.downloadUrl = fileUrl (evil);
        v.checksumSha256 = sha256Of (evil);
        auto r = install (mgr, entry, v, yaml);
        CHECK (r.failed());
        CHECK (r.getErrorMessage().contains (".."));
        CHECK_FALSE (tmp.kits().getSiblingFile ("escape.txt").exists());
    }
    SECTION ("unsafe id")
    {
        entry.id = "../k";
        v.checksumSha256 = sha256Of (zip);
        CHECK (install (mgr, entry, v, yaml).failed());
    }

    CHECK_FALSE (tmp.kits().getChildFile ("k@44100-full").exists());
    CHECK (tmp.kits().getChildFile (".partial").findChildFiles (juce::File::findFilesAndDirectories, false).isEmpty());
}

TEST_CASE ("a pre-variant install still counts as installed", "[repository][install]")
{
    ScopedMessageManager mm;
    TempRoot tmp;
    auto legacyYaml = tmp.kits().getChildFile ("oldkit/Old Kit/flamkit.yaml");
    legacyYaml.getParentDirectory().createDirectory();
    legacyYaml.replaceWithText ("name: Old\n");

    RepositoryManager mgr (tmp.kits());
    mgr.setIndexFromJson (v1Index(), "r");
    auto kit = mgr.getKits().at (0);
    CHECK (kit.isInstalled);                      // the old root-only check missed this nested layout
    CHECK (kit.variants[0].isInstalled);

    auto installed = mgr.getInstalledVariants ("oldkit");
    REQUIRE (installed.size() == 1);
    CHECK_FALSE (installed[0].hasManifest);
    CHECK (installed[0].sampleRate == 0);
    CHECK (installed[0].kitYaml == legacyYaml);

    // A v2 index for the same kit: the legacy copy keeps the kit "installed",
    // but no specific variant claims it.
    mgr.setIndexFromJson (R"({ "formatVersion": 2, "kits": [ { "id": "oldkit", "nativeSampleRate": 44100,
        "variants": [ { "sampleRate": 44100, "depth": "full", "downloadUrl": "u" } ] } ] })", "r");
    kit = mgr.getKits().at (0);
    CHECK (kit.isInstalled);
    CHECK_FALSE (kit.variants[0].isInstalled);
}

// =============================================================================
// Installed variants at load time (what the plugin switches between)
// =============================================================================

namespace {

/** Writes an install the way installVariant() leaves one: <kits>/<id>@<rate>[-<depth>]/
    <folder>/flamkit.yaml plus flamkit-install.json. Returns the kit file. */
juce::File writeInstall (const juce::File& kitsRoot, const juce::String& kitId, int rate,
                         const juce::String& depth, bool native, const juce::String& folder = "Kit")
{
    KitVariant v = makeVariant (rate, depth.toRawUTF8(), native);
    kitindex::InstalledVariant iv;
    iv.dir              = kitsRoot.getChildFile (kitindex::installDirName (kitId, v));
    iv.kitYaml          = iv.dir.getChildFile (folder + "/flamkit.yaml");
    iv.kitId            = kitId;
    iv.kitName          = "Test Kit";
    iv.version          = "1.0";
    iv.depth            = depth;
    iv.sampleRate       = rate;
    iv.nativeSampleRate = 44100;
    iv.isNative         = native;
    REQUIRE (iv.kitYaml.getParentDirectory().createDirectory());
    REQUIRE (iv.kitYaml.replaceWithText ("name: \"Test Kit\"\npieces: []\n"));
    REQUIRE (iv.dir.getChildFile (kitindex::kInstallManifestName).replaceWithText (juce::JSON::toString (kitindex::toVar (iv))));
    return iv.kitYaml;
}

} // namespace

TEST_CASE ("install directory names parse back into kit id, rate and depth", "[repository]")
{
    juce::String id, depth;
    int rate = 0;
    CHECK (kitindex::parseInstallDirName ("drskit@48000-full", id, rate, depth));
    CHECK (id == "drskit");
    CHECK (rate == 48000);
    CHECK (depth == "full");
    CHECK (kitindex::parseInstallDirName ("drskit@44100", id, rate, depth));
    CHECK (rate == 44100);
    CHECK (depth.isEmpty());

    // Round trip with installDirName().
    const auto v = makeVariant (88200, "lite", false);
    CHECK (kitindex::parseInstallDirName (kitindex::installDirName ("k", v), id, rate, depth));
    CHECK ((id == "k" && rate == 88200 && depth == "lite"));

    for (const char* bad : { "drskit", "drskit@", "@48000", "drskit@full", "drskit@48k-full", "drskit@48000-",
                             "drskit@0-full", "drskit@48000-../x", "../x@48000" })
    {
        INFO (bad);
        CHECK_FALSE (kitindex::parseInstallDirName (bad, id, rate, depth));
    }

    // From a saved kit path, even when the file is gone (sessions saved before the identity
    // was stored); the nearest enclosing install directory wins.
    CHECK (kitindex::variantIdentityFromPath ("/home/u/.config/FlamKit/kits/drskit@48000-lite/DRSKit/flamkit.yaml", id, depth));
    CHECK ((id == "drskit" && depth == "lite"));
    CHECK (kitindex::variantIdentityFromPath ("C:\\Users\\u\\FlamKit\\kits\\drskit@44100\\DRSKit\\flamkit.yaml", id, depth));
    CHECK ((id == "drskit" && depth.isEmpty()));
    CHECK_FALSE (kitindex::variantIdentityFromPath ("/home/u/kits/MyKit/flamkit.yaml", id, depth));
    CHECK_FALSE (kitindex::variantIdentityFromPath ("/home/u/drskit@48000-full", id, depth));   // that is the file itself
}

TEST_CASE ("a kit file maps to its install only when the manifest names it", "[repository][install]")
{
    TempRoot tmp;
    const auto yaml48 = writeInstall (tmp.kits(), "testkit", 48000, "full", false);

    auto iv = kitindex::findInstallOf (yaml48);
    REQUIRE (iv.has_value());
    CHECK (iv->kitId == "testkit");
    CHECK (iv->depth == "full");
    CHECK (iv->sampleRate == 48000);
    CHECK (iv->dir == tmp.kits().getChildFile ("testkit@48000-full"));

    // A second kit file inside the same install is not that variant.
    auto stray = yaml48.getParentDirectory().getSiblingFile ("Other/flamkit.yaml");
    REQUIRE (stray.getParentDirectory().createDirectory());
    REQUIRE (stray.replaceWithText ("name: Other\n"));
    CHECK_FALSE (kitindex::findInstallOf (stray).has_value());

    // Kits without install metadata: hand-made, exported, pre-variant installs.
    auto plain = tmp.dir.getChildFile ("library/MyKit/flamkit.yaml");
    REQUIRE (plain.getParentDirectory().createDirectory());
    REQUIRE (plain.replaceWithText ("name: Mine\n"));
    CHECK_FALSE (kitindex::findInstallOf (plain).has_value());

    auto legacy = tmp.kits().getChildFile ("oldkit/Old Kit/flamkit.yaml");
    REQUIRE (legacy.getParentDirectory().createDirectory());
    REQUIRE (legacy.replaceWithText ("name: Old\n"));
    CHECK_FALSE (kitindex::findInstallOf (legacy).has_value());

    CHECK_FALSE (kitindex::findInstallOf (tmp.kits().getChildFile ("gone@48000/Kit/flamkit.yaml")).has_value());
}

TEST_CASE ("installed siblings are found by kit id and exact depth", "[repository][install]")
{
    TempRoot tmp;
    const auto yaml44 = writeInstall (tmp.kits(), "testkit", 44100, "full", true);
    const auto yaml48 = writeInstall (tmp.kits(), "testkit", 48000, "full", false);
    const auto lite48 = writeInstall (tmp.kits(), "testkit", 48000, "lite", false);
    writeInstall (tmp.kits(), "testkit2", 48000, "full", false);   // a prefix-sharing other kit

    // Roots may be kits roots or install directories (library entries); duplicates collapse.
    const juce::Array<juce::File> roots { tmp.kits(), tmp.kits().getChildFile ("testkit@48000-full"),
                                          tmp.dir.getChildFile ("does-not-exist") };
    const auto full = kitindex::findInstalledVariants (roots, "testkit", "full");
    REQUIRE (full.size() == 2);
    CHECK (full[0].kitYaml == yaml44);
    CHECK (full[1].kitYaml == yaml48);

    const auto lite = kitindex::findInstalledVariants (roots, "testkit", "lite");
    REQUIRE (lite.size() == 1);
    CHECK (lite[0].kitYaml == lite48);

    CHECK (kitindex::findInstalledVariants (roots, "testkit").size() == 3);
    CHECK (kitindex::findInstalledVariants (roots, "testkit", "").empty());
    CHECK (kitindex::findInstalledVariants (roots, "../testkit").empty());

    // Choice among one depth: session rate, else the requested rate, else native, else first.
    CHECK (full[(size_t) kitindex::chooseInstalledVariant (full, 48000, 44100)].sampleRate == 48000);
    CHECK (full[(size_t) kitindex::chooseInstalledVariant (full, 44100, 48000)].sampleRate == 44100);
    CHECK (full[(size_t) kitindex::chooseInstalledVariant (full, 96000, 48000)].sampleRate == 48000);
    CHECK (full[(size_t) kitindex::chooseInstalledVariant (full, 0, 48000)].sampleRate == 48000);
    CHECK (full[(size_t) kitindex::chooseInstalledVariant (full, 96000, 0)].sampleRate == 44100);   // native
    CHECK (kitindex::chooseInstalledVariant (lite, 44100, 0) == 0);
    CHECK (kitindex::chooseInstalledVariant ({}, 48000, 48000) == -1);
}

TEST_CASE ("a search root lists plain kits and repository installs alike", "[repository][install]")
{
    TempRoot tmp;
    const auto variant = writeInstall (tmp.kits(), "testkit", 48000, "full", false, "Archive Folder");
    auto legacy = tmp.kits().getChildFile ("oldkit/Old Kit/flamkit.yaml");
    auto plain  = tmp.kits().getChildFile ("Plain/flamkit.yaml");
    for (const auto& f : { legacy, plain })
    {
        REQUIRE (f.getParentDirectory().createDirectory());
        REQUIRE (f.replaceWithText ("name: X\n"));
    }
    // Too deep to be a kit directory of this root; sample folders are never walked.
    auto deep = tmp.kits().getChildFile ("a/b/c/flamkit.yaml");
    REQUIRE (deep.getParentDirectory().createDirectory());
    REQUIRE (deep.replaceWithText ("name: Deep\n"));

    const auto kits = kitindex::kitFilesBelow (tmp.kits());
    CHECK (kits.size() == 3);
    CHECK (kits.contains (variant));
    CHECK (kits.contains (legacy));
    CHECK (kits.contains (plain));
    CHECK (kitindex::kitFilesBelow (tmp.dir.getChildFile ("missing")).isEmpty());
}

TEST_CASE ("the browser offers the session-rate variant only when another rate is installed", "[repository]")
{
    auto result = kitindex::parseIndex (v2Index(), "r");
    REQUIRE (result.kits.size() == 1);
    auto entry = result.kits[0];
    auto mark = [&] (int rate, const char* depth) {
        for (auto& v : entry.variants)
            if (v.sampleRate == rate && v.depth == depth)
                v.isInstalled = true;
        entry.isInstalled = true;
    };
    auto offered = [&] (double rate, const juce::String& depth = {}) -> juce::String {
        const int i = kitindex::sessionRateUpgrade (entry, rate, depth);
        return i < 0 ? juce::String ("-") : entry.variants[(size_t) i].key();
    };

    CHECK (offered (48000.0) == "-");            // nothing installed: the normal Download button
    mark (44100, "lite");
    CHECK (offered (48000.0) == "48000-lite");   // same depth as the installed copy
    CHECK (offered (44100.0) == "-");            // already at the session rate
    CHECK (offered (0.0) == "-");                // rate unknown
    CHECK (offered (96000.0) == "-");            // no such variant in the index
    CHECK (offered (48000.0, "full") == "48000-lite");   // full not installed: use what is
    mark (48000, "lite");
    CHECK (offered (48000.0) == "-");
    mark (44100, "full");
    CHECK (offered (48000.0, "full") == "48000-full");
    CHECK (offered (48000.0, "lite") == "-");

    CHECK (kitindex::formatSampleRate (44100) == "44.1 kHz");
    CHECK (kitindex::formatSampleRate (48000) == "48 kHz");
    CHECK (kitindex::formatSampleRate (22050) == "22.05 kHz");
    CHECK (kitindex::formatSampleRate (0).isEmpty());
    CHECK (kitindex::toWholeHz (44100.0004) == 44100);
    CHECK (kitindex::toWholeHz (-1.0) == 0);
}

// =============================================================================
// Pre-upload check of a real release archive (opt-in, hidden from the default run)
// =============================================================================

// FLAM_VARIANT_SNIPPET=<dist>/<name>.index-variant.json flam-tests "[release-archive]"
// Installs the archive (or its parts) that scripts/package_kit.py wrote next to
// the snippet through RepositoryManager::installVariant — the same fetch, join,
// SHA-256, entry-safety and extraction code the plugin runs — into
// <dist>/install-check/, then checks that every sample in the packaged variant
// manifest landed on disk. Deletes the install afterwards.
TEST_CASE ("packaged release archive installs through the client code", "[.][release-archive]")
{
    const auto snippetPath = juce::SystemStats::getEnvironmentVariable ("FLAM_VARIANT_SNIPPET", {});
    if (snippetPath.isEmpty())
        SKIP ("set FLAM_VARIANT_SNIPPET to a <name>.index-variant.json written by scripts/package_kit.py");

    ScopedMessageManager mm;
    const juce::File snippet (snippetPath);
    REQUIRE (snippet.existsAsFile());
    const auto dist = snippet.getParentDirectory();

    auto v = juce::JSON::parse (snippet);
    REQUIRE (v.getDynamicObject() != nullptr);
    // Point each URL at the file of the same name beside the snippet.
    auto localUrl = [&dist] (const juce::var& url)
    {
        return fileUrl (dist.getChildFile (url.toString().fromLastOccurrenceOf ("/", false, false)));
    };
    if (v.hasProperty ("downloadUrl"))
        v.getDynamicObject()->setProperty ("downloadUrl", localUrl (v["downloadUrl"]));
    if (auto* parts = v["parts"].getArray())
        for (auto& p : *parts)
            p.getDynamicObject()->setProperty ("url", localUrl (p["url"]));

    juce::DynamicObject::Ptr kitObj = new juce::DynamicObject();
    kitObj->setProperty ("id", "release-check");
    kitObj->setProperty ("name", snippet.getFileNameWithoutExtension());
    kitObj->setProperty ("variants", juce::Array<juce::var> { v });
    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty ("formatVersion", 2);
    root->setProperty ("kits", juce::Array<juce::var> { juce::var (kitObj.get()) });

    const auto installRoot = dist.getChildFile ("install-check");
    installRoot.deleteRecursively();
    RepositoryManager mgr (installRoot);
    auto warnings = mgr.setIndexFromJson (juce::JSON::toString (juce::var (root.get())), "local");
    INFO (warnings.joinIntoString ("; "));
    REQUIRE (warnings.isEmpty());
    const auto kit = mgr.getKits().at (0);
    REQUIRE (kit.variants.size() == 1);

    juce::File yaml;
    const auto started = juce::Time::getMillisecondCounterHiRes();
    const auto result = install (mgr, kit, kit.variants[0], yaml);
    const auto seconds = (juce::Time::getMillisecondCounterHiRes() - started) / 1000.0;
    INFO (result.getErrorMessage());
    REQUIRE (result.wasOk());
    REQUIRE (yaml.existsAsFile());

    // Every sample the packaged variant manifest lists must have been extracted.
    const auto kitDir = yaml.getParentDirectory();
    const auto manifest = juce::JSON::parse (kitDir.getChildFile ("flamkit-variant.json"));
    int listed = 0, missing = 0;
    if (auto* files = manifest["files"].getDynamicObject())
        for (const auto& prop : files->getProperties())
        {
            ++listed;
            if (! kitDir.getChildFile (prop.name.toString()).existsAsFile())
                ++missing;
        }
    WARN ("installed " << kit.variants[0].sizeBytes << " byte archive in " << seconds
          << " s: " << listed << " samples listed, " << missing << " missing; kit file "
          << yaml.getFullPathName());
    CHECK (listed > 0);
    CHECK (missing == 0);
    CHECK (mgr.getInstalledVariants ("release-check").size() == 1);

    installRoot.deleteRecursively();
}
