// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "KitSession.h"
#include "../Formats/FlamKitLoader.h"
#include "../Repository/KitIndex.h"
#include <algorithm>

namespace flam {

namespace {

juce::File fileFromPath(const juce::String& path)
{
    // juce::File asserts on relative paths; a hand-edited session could contain one.
    return juce::File::isAbsolutePath(path) ? juce::File(path) : juce::File();
}

// True if the kit at kitFile carries the reference's identity.
bool matchesIdentity(const juce::File& kitFile, const KitReference& reference)
{
    if (reference.name.isEmpty())
        return reference.dirName.isNotEmpty()
            && kitFile.getParentDirectory().getFileName() == reference.dirName;

    FlamKitLoader loader;
    const auto kit = loader.loadKit(kitFile);
    return kit != nullptr && kit->name == reference.name;
}

} // namespace

// ============================================================================
// KitReference

const juce::Identifier KitReference::treeType { "Kit" };

juce::String KitReference::getDisplayName() const
{
    if (name.isNotEmpty())
        return name;
    if (dirName.isNotEmpty())
        return dirName;
    return path;
}

KitReference KitReference::forFile(const juce::File& kitFile, const juce::String& kitName)
{
    KitReference ref;
    ref.path = kitFile.getFullPathName();
    ref.name = kitName;
    ref.dirName = kitFile.getParentDirectory().getFileName();
    return ref;
}

juce::ValueTree KitReference::toValueTree() const
{
    juce::ValueTree tree(treeType);
    tree.setProperty("path", path, nullptr);
    tree.setProperty("name", name, nullptr);
    tree.setProperty("dirName", dirName, nullptr);

    // Additive: builds without variant support ignore these, and a kit that is not an installed
    // variant writes exactly the three properties above, as before.
    if (isVariant())
    {
        tree.setProperty("kitId", kitId, nullptr);
        tree.setProperty("depth", depth, nullptr);
        if (sampleRate > 0)
            tree.setProperty("sampleRate", sampleRate, nullptr);
        if (sessionSampleRate > 0)
            tree.setProperty("sessionSampleRate", sessionSampleRate, nullptr);
    }
    return tree;
}

KitReference KitReference::fromValueTree(const juce::ValueTree& tree)
{
    KitReference ref;
    if (tree.hasType(treeType))
    {
        ref.path = tree.getProperty("path").toString();
        ref.name = tree.getProperty("name").toString();
        ref.dirName = tree.getProperty("dirName").toString();

        ref.kitId = tree.getProperty("kitId").toString();
        if (ref.isVariant())
        {
            ref.depth = tree.getProperty("depth").toString();
            ref.sampleRate = juce::jmax(0, static_cast<int>(tree.getProperty("sampleRate", 0)));
            ref.sessionSampleRate = juce::jmax(0, static_cast<int>(tree.getProperty("sessionSampleRate", 0)));
        }
    }
    return ref;
}

// ============================================================================
// Kit search

juce::File findKit(const KitReference& reference, const juce::Array<juce::File>& searchRoots)
{
    if (reference.isEmpty())
        return {};

    const auto saved = fileFromPath(reference.path);
    if (saved.existsAsFile())
        return saved;

    // Unique, existing directories only; the saved location's own directory is gone.
    juce::Array<juce::File> roots;
    for (const auto& root : searchRoots)
        if (root.isDirectory())
            roots.addIfNotAlreadyThere(root);

    juce::Array<juce::File> tried;
    auto tryCandidate = [&](const juce::File& candidate) {
        if (tried.contains(candidate) || !candidate.existsAsFile())
            return false;
        tried.add(candidate);
        return matchesIdentity(candidate, reference);
    };

    // The kits below each root, plain kit directories and repository installs alike (an
    // install keeps its kit one level down, in the archive's folder).
    std::vector<juce::Array<juce::File>> candidates;
    for (const auto& root : roots)
        candidates.push_back(kitindex::kitFilesBelow(root));

    // 1. Same directory name under a known root (the common "moved the kits folder" case).
    if (reference.dirName.isNotEmpty())
        for (const auto& kits : candidates)
            for (const auto& candidate : kits)
                if (candidate.getParentDirectory().getFileName() == reference.dirName && tryCandidate(candidate))
                    return candidate;

    // 2. Kit directory renamed: match on the kit name alone.
    if (reference.name.isNotEmpty())
        for (const auto& kits : candidates)
            for (const auto& candidate : kits)
                if (tryCandidate(candidate))
                    return candidate;

    return {};
}

// ============================================================================
// Mixer state

juce::ValueTree matchChannelsToLayout(const juce::ValueTree& mixerState, const std::vector<juce::String>& layout)
{
    static const juce::Identifier channelType("Channel"), nameId("name"), indexId("index");

    auto namedAndUnique = [](const juce::StringArray& names) {
        for (int i = 0; i < names.size(); ++i)
            if (names[i].isEmpty() || names.indexOf(names[i]) != i)
                return false;
        return !names.isEmpty();
    };

    juce::StringArray target;
    for (const auto& name : layout)
        target.add(name);

    juce::StringArray saved;
    for (const auto& child : mixerState)
        if (child.hasType(channelType))
            saved.add(child[nameId].toString());

    const bool byName = namedAndUnique(saved) && namedAndUnique(target)
                     && std::any_of(saved.begin(), saved.end(), [&](const juce::String& n) { return target.contains(n); });
    if (!byName)
        return mixerState;

    auto matched = mixerState.createCopy();
    for (int i = matched.getNumChildren(); --i >= 0;)
    {
        auto child = matched.getChild(i);
        if (!child.hasType(channelType))
            continue;

        if (const int index = target.indexOf(child[nameId].toString()); index >= 0)
            child.setProperty(indexId, index, nullptr);
        else
            matched.removeChild(i, nullptr);
    }
    return matched;
}

KitLocations KitLocations::fromSettings()
{
    return { [] { return KitSettings::chooseDefaultKit(); },
             [] { return KitSettings::getSearchRoots(); } };
}

// ============================================================================
// KitSettings

namespace KitSettings
{

juce::PropertiesFile::Options options()
{
    // Must stay identical to the options the editor has always used, or existing users lose
    // their library. (Linux: ~/.FLAM/FLAM.settings.)
    juce::PropertiesFile::Options opts;
    opts.applicationName = "FLAM";
    opts.filenameSuffix = ".settings";
    opts.osxLibrarySubFolder = "Application Support";
    return opts;
}

namespace {

juce::StringArray getLibraryPaths()
{
    juce::PropertiesFile props(options());
    auto paths = juce::StringArray::fromTokens(props.getValue("kitPaths"), "|", "");
    paths.removeEmptyStrings();
    return paths;
}

} // namespace

std::vector<juce::File> getLibraryKits()
{
    std::vector<juce::File> kits;
    for (const auto& path : getLibraryPaths())
        if (auto file = fileFromPath(path); file.existsAsFile())
            kits.push_back(file);
    return kits;
}

void setLibraryKits(const std::vector<juce::File>& kits)
{
    juce::StringArray paths;
    for (const auto& kit : kits)
        paths.add(kit.getFullPathName());

    juce::PropertiesFile props(options());
    props.setValue("kitPaths", paths.joinIntoString("|"));
    props.save();
}

juce::File getLastLoadedKit()
{
    juce::PropertiesFile props(options());
    return fileFromPath(props.getValue("lastLoadedKit"));
}

void setLastLoadedKit(const juce::File& kitFile)
{
    juce::PropertiesFile props(options());
    props.setValue("lastLoadedKit", kitFile.getFullPathName());
    props.save();
}

juce::File getRepositoryKitsDirectory()
{
    // Mirrors RepositoryManager::kitInstallDir() (private there).
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
        .getChildFile("FlamKit/kits");
}

juce::File chooseDefaultKit()
{
    const auto library = getLibraryKits();
    const auto last = getLastLoadedKit();

    for (const auto& kit : library)
        if (kit == last)
            return kit;

    return library.empty() ? juce::File() : library.front();
}

juce::Array<juce::File> getSearchRoots()
{
    juce::Array<juce::File> roots;

    // Every library entry, even one whose kit has gone: its parent folder may still hold the
    // kit under a new name, or the user may have moved the whole kits folder's contents.
    for (const auto& path : getLibraryPaths())
        if (auto file = fileFromPath(path); file != juce::File())
            roots.addIfNotAlreadyThere(file.getParentDirectory().getParentDirectory());

    roots.addIfNotAlreadyThere(getRepositoryKitsDirectory());
    return roots;
}

} // namespace KitSettings

} // namespace flam
