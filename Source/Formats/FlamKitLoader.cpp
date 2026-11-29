// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "FlamKitLoader.h"

#include <cmath>
#include <locale>
#include <sstream>
#include <stdexcept>

#ifdef FLAM_YAML_SUPPORT
#include <yaml-cpp/yaml.h>
#endif

namespace flam {

FlamKitLoader::FlamKitLoader() = default;

FlamKitLoader::~FlamKitLoader() = default;

std::unique_ptr<DrumKit> FlamKitLoader::loadKit(const juce::File& kitFile)
{
    lastError.clear();

    if (!kitFile.existsAsFile())
    {
        lastError = "Kit file does not exist: " + kitFile.getFullPathName();
        return nullptr;
    }

    auto content = kitFile.loadFileAsString();
    if (content.isEmpty())
    {
        lastError = "Could not read kit file: " + kitFile.getFullPathName();
        return nullptr;
    }

    std::unique_ptr<DrumKit> kit;

    auto extension = kitFile.getFileExtension().toLowerCase();
    if (extension == ".yaml" || extension == ".yml")
    {
#ifdef FLAM_YAML_SUPPORT
        kit = parseYamlKit(content, kitFile);
#else
        lastError = "YAML support not available. Build with yaml-cpp library to enable YAML parsing.\n"
                    "On NixOS: run 'nix-shell' before building to include yaml-cpp dependency.";
        return nullptr;
#endif
    }
    else
    {
        lastError = "Unsupported file format (expected .yaml or .yml): " + extension;
        return nullptr;
    }

    if (!kit)
    {
        // Keep the parser's specific message (e.g. an unsupported formatVersion).
        if (lastError.isEmpty())
            lastError = "Failed to parse kit file";
        return nullptr;
    }

    // Relative sample/cover paths are resolved against the kit file during
    // parsing (see parseYamlKit + resolveRelativePath), so they are already
    // absolute here. No post-pass needed.

    if (kit && validateKit(*kit))
    {
        return kit;
    }

    return nullptr;
}

bool FlamKitLoader::saveKit(const DrumKit& kit, const juce::File& kitFile)
{
    nonPortablePaths.clear();

    if (!validateKit(kit))
    {
        lastError = "Invalid kit data: " + lastError;
        return false;
    }

    juce::String content;

    auto extension = kitFile.getFileExtension().toLowerCase();
    if (extension == ".yaml" || extension == ".yml")
    {
#ifdef FLAM_YAML_SUPPORT
        content = serializeKitToYaml(kit, kitFile);
#else
        lastError = "YAML support not available. Build with yaml-cpp library to enable YAML serialization.\n"
                    "On NixOS: run 'nix-shell' before building to include yaml-cpp dependency.";
        return false;
#endif
    }
    else
    {
        lastError = "Unsupported file format (expected .yaml or .yml): " + extension;
        return false;
    }
    
    if (content.isEmpty())
    {
        lastError = "Failed to serialize kit data";
        return false;
    }
    
    // UTF-8 with '\n' line endings on every OS (JUCE defaults to "\r\n"), so a kit
    // diffs cleanly in version control whichever machine exported it.
    if (!kitFile.replaceWithText(content, false, false, "\n"))
    {
        lastError = "Failed to write kit file: " + kitFile.getFullPathName();
        return false;
    }
    
    return true;
}

std::unique_ptr<DrumKit> FlamKitLoader::parseYamlKit(const juce::String& content, const juce::File& kitFile)
{
#ifdef FLAM_YAML_SUPPORT
    auto kit = std::make_unique<DrumKit>();

    // Every float key is read through readFloat(). yaml-cpp accepts ".nan" and ".inf",
    // which would otherwise reach the engine as a NaN gain or an infinite envelope time.
    struct NonFiniteValue : std::runtime_error { using std::runtime_error::runtime_error; };
    const auto readFloat = [&kitFile](const YAML::Node& parent, const char* key)
    {
        const YAML::Node node = parent[key];
        const auto value = node.as<float>();
        if (!std::isfinite(value))
            throw NonFiniteValue((kitFile.getFileName() + " line " + juce::String(node.Mark().line + 1)
                                  + ": " + key + " is " + juce::String(node.Scalar())
                                  + ", but it must be a finite number").toStdString());
        return value;
    };

    try
    {
        YAML::Node root = YAML::Load(content.toStdString());

        if (!root.IsMap())
        {
            lastError = kitFile.getFileName() + " is not a kit definition: expected keys such as name and pieces";
            return nullptr;
        }

        // Check the version before reading anything else: a newer schema may use
        // keys this parser would misread. Kits written before the field existed are v1.
        kit->formatVersion = 1;
        if (const auto versionNode = root["formatVersion"])
        {
            int version = 0;
            if (!versionNode.IsScalar() || !YAML::convert<int>::decode(versionNode, version) || version < 1)
            {
                const juce::String shown = versionNode.IsScalar() ? juce::String(versionNode.Scalar()) : juce::String("(not a number)");
                lastError = kitFile.getFileName() + " has an invalid formatVersion " + shown
                          + ": it must be a whole number, 1 or higher";
                return nullptr;
            }

            if (version > FLAMKIT_FORMAT_VERSION)
            {
                lastError = kitFile.getFileName() + " uses kit format version " + juce::String(version)
                          + ", but this version of FlamKit reads kit format version "
                          + juce::String(FLAMKIT_FORMAT_VERSION) + " and older. Update FlamKit to load this kit.";
                return nullptr;
            }

            kit->formatVersion = version;
        }

        // Parse root level fields
        if (root["name"])
            kit->name = root["name"].as<std::string>();
        if (root["author"])
            kit->author = root["author"].as<std::string>();
        if (root["version"])
            kit->version = root["version"].as<std::string>();
        if (root["description"])
            kit->description = root["description"].as<std::string>();
        if (root["coverImage"])
        {
            const juce::String coverPath(root["coverImage"].as<std::string>());
            if (coverPath.isNotEmpty())
                kit->coverImageFile = resolveRelativePath(kitFile, coverPath);
        }
        if (root["tags"] && root["tags"].IsSequence())
        {
            for (const auto& tagNode : root["tags"])
                kit->tags.push_back(tagNode.as<std::string>());
        }

        // Parse channels
        if (root["channels"] && root["channels"].IsSequence())
        {
            for (const auto& channelNode : root["channels"])
            {
                if (channelNode["name"])
                {
                    kit->channelNames.push_back(channelNode["name"].as<std::string>());
                }
            }
        }

        // Parse settings
        if (root["settings"])
        {
            auto settings = root["settings"];
            if (settings["masterGain"])
                kit->settings.masterGain = readFloat(settings, "masterGain");
            if (settings["maxPolyphony"])
                kit->settings.maxPolyphony = settings["maxPolyphony"].as<int>();
            if (settings["useRoundRobin"])
                kit->settings.useRoundRobin = settings["useRoundRobin"].as<bool>();
            if (settings["defaultHumanization"])
                kit->settings.defaultHumanization = readFloat(settings, "defaultHumanization");
        }

        // Parse pieces
        if (root["pieces"] && root["pieces"].IsSequence())
        {
            for (const auto& pieceNode : root["pieces"])
            {
                DrumPiece piece;

                if (pieceNode["name"])
                    piece.name = pieceNode["name"].as<std::string>();
                if (pieceNode["midiNote"])
                    piece.midiNote = pieceNode["midiNote"].as<int>();

                // Parse articulations
                if (pieceNode["articulations"] && pieceNode["articulations"].IsSequence())
                {
                    for (const auto& artNode : pieceNode["articulations"])
                    {
                        Articulation art;

                        if (artNode["name"])
                            art.name = artNode["name"].as<std::string>();
                        if (artNode["chokeGroup"])
                            art.chokeGroup = artNode["chokeGroup"].as<int>();
                        if (artNode["attackTime"])
                            art.attackTime = readFloat(artNode, "attackTime");
                        if (artNode["holdTime"])
                            art.holdTime = readFloat(artNode, "holdTime");
                        if (artNode["decayTime"])
                            art.decayTime = readFloat(artNode, "decayTime");
                        if (artNode["sustainLevel"])
                            art.sustainLevel = readFloat(artNode, "sustainLevel");
                        if (artNode["releaseTime"])
                            art.releaseTime = readFloat(artNode, "releaseTime");

                        // Parse layers
                        if (artNode["layers"] && artNode["layers"].IsSequence())
                        {
                            for (const auto& layerNode : artNode["layers"])
                            {
                                SampleLayer layer;

                                // Resolve the sample path against the kit file's
                                // directory immediately. resolveRelativePath never
                                // builds a juce::File from a bare relative string, so
                                // it won't trip JUCE's absolute-path assertion.
                                std::string sampleFilePath;
                                if (layerNode["sampleFile"])
                                    sampleFilePath = layerNode["sampleFile"].as<std::string>();

                                if (layerNode["velocityMin"])
                                    layer.velocityMin = readFloat(layerNode, "velocityMin");
                                if (layerNode["velocityMax"])
                                    layer.velocityMax = readFloat(layerNode, "velocityMax");
                                if (layerNode["gain"])
                                    layer.gain = readFloat(layerNode, "gain");
                                if (layerNode["roundRobinGroup"])
                                    layer.roundRobinGroup = layerNode["roundRobinGroup"].as<int>();

                                art.layers.push_back(layer);

                                // Store the resolved (absolute) file in the layer we just added
                                if (!sampleFilePath.empty())
                                    art.layers.back().sampleFile = resolveRelativePath(kitFile, juce::String(sampleFilePath));
                            }
                        }

                        piece.articulations.push_back(art);
                    }
                }

                kit->pieces.push_back(piece);
            }
        }
    }
    catch (const YAML::Exception& e)
    {
        lastError = "YAML parsing error: " + juce::String(e.what());
        return nullptr;
    }
    catch (const NonFiniteValue& e)
    {
        lastError = juce::String(e.what());
        return nullptr;
    }

    return kit;
#else
    (void)content;  // Suppress unused parameter warning
    lastError = "YAML support not compiled in";
    return nullptr;
#endif
}

namespace {
    // Characters YAML does not allow raw in a document (outside its printable set), plus the
    // ones it treats as line breaks or a byte-order mark. They must be written as escapes.
    bool needsYamlEscape(juce::juce_wchar c)
    {
        return c < 0x20 || c == 0x7f
            || (c >= 0x80 && c <= 0x9f)          // C1 controls, including NEL (0x85)
            || c == 0x2028 || c == 0x2029        // line and paragraph separators
            || c == 0xfeff || c == 0xfffe || c == 0xffff;
    }

    bool isSurrogate(juce::juce_wchar c) { return c >= 0xd800 && c <= 0xdfff; }

    // Quote a scalar so the YAML parser reads it back verbatim: double-quoted, with
    // backslashes, quotes and every non-printable character escaped. Safe for arbitrary
    // strings (names, multi-line descriptions, paths with spaces).
    juce::String yamlQuote(const juce::String& s)
    {
        juce::String out("\"");
        for (auto p = s.getCharPointer(); !p.isEmpty();)
        {
            const auto c = p.getAndAdvance();
            switch (c)
            {
                case '\\': out << "\\\\"; break;
                case '"':  out << "\\\""; break;
                case '\n': out << "\\n";  break;
                case '\r': out << "\\r";  break;
                case '\t': out << "\\t";  break;
                default:
                    if (needsYamlEscape(c))
                        out << "\\u" << juce::String::toHexString((int) c).paddedLeft('0', 4).toUpperCase();
                    else if (isSurrogate(c))
                        out << (juce::juce_wchar) 0xfffd;   // not a character; no YAML spelling exists
                    else
                        out << c;
            }
        }
        return out << "\"";
    }

    // Shortest decimal (6-9 significant digits) that reads back as the same float.
    // juce::String(float) keeps only 6, which silently changes values on a round trip.
    // The classic locale keeps '.' as the decimal point whatever locale the host set.
    juce::String yamlFloat(float value)
    {
        std::string text;
        for (int digits = 6; digits <= 9; ++digits)
        {
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out.precision(digits);
            out << value;
            text = out.str();

            std::istringstream in(text);
            in.imbue(std::locale::classic());
            float parsed = 0.0f;
            if (in >> parsed && juce::exactlyEqual(parsed, value))
                break;
        }
        return juce::String(text);
    }

    // Names the first float field that is NaN or infinite, such as
    // `pieces[0].articulations[0].layers[2].gain (piece "Kick")`; empty when all are finite.
    juce::String findNonFiniteField(const DrumKit& kit)
    {
        const auto bad = [](float value) { return !std::isfinite(value); };

        if (bad(kit.settings.masterGain))          return "settings.masterGain";
        if (bad(kit.settings.defaultHumanization)) return "settings.defaultHumanization";

        for (size_t p = 0; p < kit.pieces.size(); ++p)
        {
            const auto& piece = kit.pieces[p];
            for (size_t a = 0; a < piece.articulations.size(); ++a)
            {
                const auto& art = piece.articulations[a];
                const auto at = [&](const juce::String& field)
                {
                    return "pieces[" + juce::String(p) + "].articulations[" + juce::String(a) + "]."
                         + field + " (piece " + piece.name.quoted() + ")";
                };

                if (bad(art.attackTime))   return at("attackTime");
                if (bad(art.holdTime))     return at("holdTime");
                if (bad(art.decayTime))    return at("decayTime");
                if (bad(art.sustainLevel)) return at("sustainLevel");
                if (bad(art.releaseTime))  return at("releaseTime");

                for (size_t l = 0; l < art.layers.size(); ++l)
                {
                    const auto& layer = art.layers[l];
                    const auto layerField = [&](const char* field)
                    {
                        return at("layers[" + juce::String(l) + "]." + field);
                    };

                    if (bad(layer.velocityMin)) return layerField("velocityMin");
                    if (bad(layer.velocityMax)) return layerField("velocityMax");
                    if (bad(layer.gain))        return layerField("gain");
                }
            }
        }
        return {};
    }
}

juce::String FlamKitLoader::pathForKitFile(const juce::File& file, const juce::File& kitDirectory)
{
    if (file == juce::File())
        return {};

    // Inside the kit folder: relative, '/'-separated, so the folder can move between machines and OSes.
    // On macOS and Linux '\' is an ordinary file-name character, but the loader reads it as a
    // separator, so a name containing one has no relative spelling and is handled like a file
    // outside the folder.
    const bool windowsSeparators = juce::File::getSeparatorChar() == '\\';
    if (file.isAChildOf(kitDirectory))
    {
        auto relative = file.getRelativePathFrom(kitDirectory);

        if (windowsSeparators || !relative.containsChar('\\'))
        {
            relative = relative.replaceCharacter('\\', '/');

            // On macOS and Linux a leading '~' reads back as a home directory ("~/x", "~user/x"),
            // so a folder or file named "~takes" is written "./~takes/...", which stays relative.
            return relative.startsWithChar('~') ? "./" + relative : relative;
        }
    }

    // Otherwise write the absolute path: a relative "../" path would break as soon as the kit
    // folder is moved or zipped on its own. The file stays loadable on this machine and is
    // reported to the caller. (The loader keeps '\' in absolute paths.)
    nonPortablePaths.add(file);
    return file.getFullPathName();
}

juce::String FlamKitLoader::serializeKitToYaml(const DrumKit& kit, const juce::File& kitFile)
{
    // Full YAML serialization matching the schema parseYamlKit() reads back.
    const juce::File kitDirectory = kitFile.getParentDirectory();

    juce::String yaml;
    yaml << "formatVersion: " << juce::String(FLAMKIT_FORMAT_VERSION) << "\n";
    yaml << "name: " << yamlQuote(kit.name) << "\n";
    yaml << "author: " << yamlQuote(kit.author) << "\n";
    yaml << "version: " << yamlQuote(kit.version) << "\n";
    yaml << "description: " << yamlQuote(kit.description) << "\n";

    if (kit.coverImageFile != juce::File())
        yaml << "coverImage: " << yamlQuote(pathForKitFile(kit.coverImageFile, kitDirectory)) << "\n";

    if (!kit.tags.empty())
    {
        yaml << "tags:\n";
        for (const auto& tag : kit.tags)
            yaml << "  - " << yamlQuote(tag) << "\n";
    }

    if (!kit.channelNames.empty())
    {
        yaml << "channels:\n";
        for (const auto& ch : kit.channelNames)
            yaml << "  - name: " << yamlQuote(ch) << "\n";
    }

    yaml << "settings:\n";
    yaml << "  masterGain: " << yamlFloat(kit.settings.masterGain) << "\n";
    yaml << "  maxPolyphony: " << juce::String(kit.settings.maxPolyphony) << "\n";
    yaml << "  useRoundRobin: " << (kit.settings.useRoundRobin ? "true" : "false") << "\n";
    yaml << "  defaultHumanization: " << yamlFloat(kit.settings.defaultHumanization) << "\n";

    yaml << "pieces:\n";
    for (const auto& piece : kit.pieces)
    {
        yaml << "  - name: " << yamlQuote(piece.name) << "\n";
        yaml << "    midiNote: " << juce::String(piece.midiNote) << "\n";
        yaml << "    articulations:\n";
        for (const auto& art : piece.articulations)
        {
            yaml << "      - name: " << yamlQuote(art.name) << "\n";
            yaml << "        chokeGroup: " << juce::String(art.chokeGroup) << "\n";
            yaml << "        attackTime: " << yamlFloat(art.attackTime) << "\n";
            yaml << "        holdTime: " << yamlFloat(art.holdTime) << "\n";
            yaml << "        decayTime: " << yamlFloat(art.decayTime) << "\n";
            yaml << "        sustainLevel: " << yamlFloat(art.sustainLevel) << "\n";
            yaml << "        releaseTime: " << yamlFloat(art.releaseTime) << "\n";
            yaml << "        layers:\n";
            for (const auto& layer : art.layers)
            {
                yaml << "          - sampleFile: " << yamlQuote(pathForKitFile(layer.sampleFile, kitDirectory)) << "\n";
                yaml << "            velocityMin: " << yamlFloat(layer.velocityMin) << "\n";
                yaml << "            velocityMax: " << yamlFloat(layer.velocityMax) << "\n";
                yaml << "            gain: " << yamlFloat(layer.gain) << "\n";
                yaml << "            roundRobinGroup: " << juce::String(layer.roundRobinGroup) << "\n";
            }
        }
    }

    return yaml;
}

bool FlamKitLoader::validateKit(const DrumKit& kit)
{
    if (kit.name.isEmpty())
    {
        lastError = "Kit must have a name";
        return false;
    }
    
    if (kit.pieces.empty())
    {
        lastError = "Kit must have at least one drum piece";
        return false;
    }
    
    for (const auto& piece : kit.pieces)
    {
        if (piece.articulations.empty())
        {
            lastError = "Drum piece '" + piece.name + "' must have at least one articulation";
            return false;
        }
        
        for (const auto& art : piece.articulations)
        {
            if (art.layers.empty())
            {
                lastError = "Articulation '" + art.name + "' must have at least one sample layer";
                return false;
            }
        }
    }

    // saveKit would write NaN or infinity as "nan"/"inf", which no loader reads back.
    if (const auto field = findNonFiniteField(kit); field.isNotEmpty())
    {
        lastError = field + " is not a finite number (it is NaN or infinite)";
        return false;
    }

    return true;
}

juce::File FlamKitLoader::resolveRelativePath(const juce::File& kitFile, const juce::String& relativePath)
{
    // Absolute paths (older FlamForge exports) still load, on the machine that wrote them.
    // JUCE also counts a leading '~' as absolute on macOS and Linux (a home directory).
    // A "./" prefix is never absolute, which is how saveKit writes relative paths that
    // begin with '~'; getChildFile() strips it.
    if (juce::File::isAbsolutePath(relativePath))
    {
        return juce::File(relativePath);
    }

    // A kit may be authored on any OS, so '\' separates components just like '/'.
    // getChildFile() converts '/' to the native separator on Windows.
    return kitFile.getParentDirectory().getChildFile(relativePath.replaceCharacter('\\', '/'));
}

} // namespace flam