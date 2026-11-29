// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "PluginProcessor.h"
#include "PluginEditor.h"
#include "../Formats/FlamKitLoader.h"
#include "../Repository/RepositoryManager.h"
#include "../UI/RepoSourcesComponent.h"
#include <algorithm>
#include <thread>
#include <cmath>

#if JucePlugin_Build_Standalone
// openStandaloneAudioMidiSettings() is defined in StandaloneApp.cpp, which has the full JUCE
// standalone include chain (juce_audio_devices → juce_StandaloneFilterWindow) in the right order.
// We can't include juce_StandaloneFilterWindow.h here directly because that header requires
// juce_audio_devices to already be in scope, which is only guaranteed via the module unity build.
namespace flam { void openStandaloneAudioMidiSettings(); }
#endif

namespace flam {

// Kit tile component that displays kit information
class KitTileComponent : public juce::Component
{
public:
    KitTileComponent(const juce::File& kitFile, std::function<void(juce::File)> onSelect, std::function<void(juce::File)> onDelete)
        : file(kitFile), selectCallback(onSelect), deleteCallback(onDelete)
    {
        // Load kit metadata
        auto loader = std::make_unique<FlamKitLoader>();
        kit = loader->loadKit(kitFile);

        // Load cover image if available
        if (kit && kit->coverImageFile.existsAsFile())
        {
            coverImage = juce::ImageFileFormat::loadFrom(kit->coverImageFile);
        }

        // Create delete button
        deleteButton = std::make_unique<juce::TextButton>("X");
        deleteButton->setSize(24, 24);
        deleteButton->onClick = [this]() {
            if (deleteCallback)
                deleteCallback(file);
        };
        deleteButton->setAlpha(0.0f); // Hidden by default
        deleteButton->setMouseCursor(juce::MouseCursor::PointingHandCursor);
        deleteButton->addMouseListener(this, false); // Don't consume events
        addAndMakeVisible(deleteButton.get());
    }

    void paint(juce::Graphics& g) override
    {
        auto bounds = getLocalBounds().toFloat().reduced(8.0f);
        const juce::Colour cardBase = isMouseOver ? juce::Colour(FlamColors::Interactive)
                                                  : juce::Colour(FlamColors::Elevated);

        // Gradient fill gives the card a subtle lifted-surface feel
        FlamLookAndFeel::paintGradientFill(g, bounds,
                                            cardBase.brighter(0.06f),
                                            cardBase.darker(0.06f),
                                            8.0f);

        // Soft glow around the card border on hover
        if (isMouseOver)
            FlamLookAndFeel::paintAccentGlow(g, bounds,
                                              juce::Colour(FlamColors::AccentBlue), 5.0f);

        g.setColour(isMouseOver ? juce::Colour(FlamColors::AccentBlue).withAlpha(0.7f)
                                : juce::Colour(FlamColors::BorderSubtle));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 8.0f, 1.5f);

        auto contentBounds = bounds.reduced(8.0f);

        // Cover image or recessed placeholder
        auto imageBounds = contentBounds.removeFromTop(contentBounds.getHeight() * 0.5f);
        if (coverImage.isValid())
        {
            g.drawImage(coverImage, imageBounds, juce::RectanglePlacement::centred);
        }
        else
        {
            g.setColour(juce::Colour(FlamColors::Surface));
            g.fillRoundedRectangle(imageBounds, 4.0f);
            FlamLookAndFeel::paintInnerShadow(g, imageBounds,
                                               juce::Colours::black.withAlpha(0.45f), 4.0f, 4.0f);
            g.setColour(juce::Colour(FlamColors::TextDisabled));
            g.setFont(FlamType::display());
            g.drawText("FLAM", imageBounds, juce::Justification::centred);
        }

        contentBounds.removeFromTop(8.0f);

        g.setColour(juce::Colour(FlamColors::TextPrimary));
        g.setFont(FlamType::labelBold());
        g.drawText(kit ? kit->name : "Unknown Kit",
                   contentBounds.removeFromTop(17.0f), juce::Justification::centredLeft);

        g.setColour(juce::Colour(FlamColors::TextSecondary));
        g.setFont(FlamType::caption());
        g.drawText(kit && kit->author.isNotEmpty() ? kit->author : "",
                   contentBounds.removeFromTop(14.0f), juce::Justification::centredLeft);

        g.drawText(kit && kit->version.isNotEmpty() ? ("v" + kit->version) : "",
                   contentBounds.removeFromTop(14.0f), juce::Justification::centredLeft);

        contentBounds.removeFromTop(4.0f);

        g.setColour(juce::Colour(FlamColors::TextDisabled));
        g.setFont(FlamType::micro());
        if (kit)
        {
            juce::String stats = juce::String(kit->getDrumPieceCount()) + " drums · " +
                                 juce::String(kit->getTotalSampleCount()) + " samples";
            g.drawText(stats, contentBounds.removeFromTop(13.0f), juce::Justification::centredLeft);
        }
    }

    void resized() override
    {
        // Position delete button in top-right corner
        deleteButton->setBounds(getWidth() - 32, 8, 24, 24);
    }

    void mouseEnter(const juce::MouseEvent& e) override
    {
        isMouseOver = true;
        updateDeleteButtonVisibility();
        repaint();
    }

    void mouseExit(const juce::MouseEvent& e) override
    {
        // Only hide if we're actually leaving the component entirely
        // Don't hide when entering a child component (like the delete button)
        if (!getLocalBounds().contains(e.getPosition()))
        {
            isMouseOver = false;
            updateDeleteButtonVisibility();
            repaint();
        }
    }

    void mouseMove(const juce::MouseEvent& e) override
    {
        // Keep button visible if mouse is within bounds
        if (getLocalBounds().contains(e.getPosition()))
        {
            isMouseOver = true;
            updateDeleteButtonVisibility();
        }
    }

    void updateDeleteButtonVisibility()
    {
        deleteButton->setAlpha(isMouseOver ? 1.0f : 0.0f);
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        // Don't select if clicking on delete button
        if (!deleteButton->getBounds().contains(e.getPosition()))
        {
            if (selectCallback)
                selectCallback(file);
        }
    }

private:
    juce::File file;
    std::function<void(juce::File)> selectCallback;
    std::function<void(juce::File)> deleteCallback;
    std::unique_ptr<DrumKit> kit;
    juce::Image coverImage;
    std::unique_ptr<juce::TextButton> deleteButton;
    bool isMouseOver = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(KitTileComponent)
};

// Main tab component containing drum pads only (mixer moved to Mixer tab)
class FlamAudioProcessorEditor::MainTabComponent : public juce::Component
{
public:
    MainTabComponent(juce::GroupComponent* padsGroup, juce::OwnedArray<DrumPad>* pads)
        : drumPadsGroup(padsGroup)
        , drumPads(pads)
    {
        addAndMakeVisible(drumPadsGroup);
    }

    void resized() override
    {
        auto bounds = getLocalBounds().reduced(10);

        // Drum pads fill the entire area
        drumPadsGroup->setBounds(bounds);
        auto padContent = bounds.reduced(15, 25);

        // Calculate grid dimensions based on number of pads
        const int numPads = drumPads->size();
        if (numPads > 0)
        {
            const int cols = static_cast<int>(std::ceil(std::sqrt(static_cast<float>(numPads))));
            const int rows = static_cast<int>(std::ceil(static_cast<float>(numPads) / cols));

            const int padSpacing = 8;
            const int padWidth = (padContent.getWidth() - (cols - 1) * padSpacing) / cols;
            const int padHeight = (padContent.getHeight() - (rows - 1) * padSpacing) / rows;

            for (int i = 0; i < numPads; ++i)
            {
                int row = i / cols;
                int col = i % cols;
                int x = padContent.getX() + col * (padWidth + padSpacing);
                int y = padContent.getY() + row * (padHeight + padSpacing);
                (*drumPads)[i]->setBounds(x, y, padWidth, padHeight);
            }
        }
    }

private:
    juce::GroupComponent* drumPadsGroup;
    juce::OwnedArray<DrumPad>* drumPads;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MainTabComponent)
};

// File browser for adding external kits
class FileBrowserWindow : public juce::DocumentWindow,
                          public juce::FileBrowserListener
{
public:
    FileBrowserWindow(FlamAudioProcessorEditor* editor)
        : DocumentWindow("Add Kit from File System",
                        juce::Desktop::getInstance().getDefaultLookAndFeel()
                            .findColour(juce::ResizableWindow::backgroundColourId),
                        DocumentWindow::closeButton)
        , owner(editor)
        , wildcard("flamkit.yaml", "*", "FLAM Kit Files")
        , browser(juce::FileBrowserComponent::openMode |
                  juce::FileBrowserComponent::canSelectFiles |
                  juce::FileBrowserComponent::canSelectDirectories,
                  juce::File::getSpecialLocation(juce::File::userHomeDirectory),
                  &wildcard,
                  nullptr)
    {
        browser.addListener(this);
        setContentOwned(&browser, true);
        setResizable(true, true);
        centreWithSize(600, 400);
        setVisible(true);
        setAlwaysOnTop(true);
    }

    ~FileBrowserWindow() override
    {
        browser.removeListener(this);
    }

    void closeButtonPressed() override
    {
        owner->fileBrowserWindow.reset();
    }

    void selectionChanged() override {}
    void fileClicked(const juce::File&, const juce::MouseEvent&) override {}

    void fileDoubleClicked(const juce::File& file) override
    {
        juce::File kitFile = file;

        // If it's a directory, look for flamkit.yaml inside it
        if (file.isDirectory())
            kitFile = file.getChildFile("flamkit.yaml");

        // If the selected file is named flamkit.yaml, use it
        if (kitFile.existsAsFile() && kitFile.getFileName() == "flamkit.yaml")
        {
            // Add to kit library (persists to settings)
            owner->addKitToLibrary(kitFile);

            // Load the kit
            owner->loadKitFromPath(kitFile);

            // Refresh the kit list
            owner->scanForKits();
            owner->fileBrowserWindow.reset();

            // Reopen kit browser with updated list
            owner->openKitBrowser();
        }
    }

    void browserRootChanged(const juce::File&) override {}

private:
    FlamAudioProcessorEditor* owner;
    juce::WildcardFileFilter wildcard;
    juce::FileBrowserComponent browser;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FileBrowserWindow)
};

// ── RemoteKitTileComponent ─────────────────────────────────────────────────────
// One card in the Browse tab: cover art, metadata, license badge, and a
// download button (replaced by a ProgressBar while in progress).  An
// "Installed" overlay badge appears when the kit is already on disk, naming the
// installed sample rates; when none of them is the session's, the button offers
// the session-rate variant instead.
class RemoteKitTileComponent : public juce::Component
{
public:
    // rate <= 0: the manager's preferred (session) rate. Otherwise that exact variant.
    using DownloadFn = std::function<void (const juce::String& kitId, int rate, const juce::String& depth)>;

    RemoteKitTileComponent (const KitIndexEntry& entry, DownloadFn onDownload,
                            double sessionRate, const juce::String& sessionDepth)
        : entry_ (entry)
        , downloadCallback_ (std::move (onDownload))
        , sessionRate_ (sessionRate)
        , sessionDepth_ (sessionDepth)
        , progressBar_ (progressValue_)   // ProgressBar keeps a double& — progressValue_
    {                                     // must be declared before progressBar_ in the class.
        downloadButton_.onClick = [this]
        {
            if (! downloadCallback_)
                return;
            if (const auto* v = upgradeVariant())
                downloadCallback_ (entry_.id, v->sampleRate, v->depth);
            else
                downloadCallback_ (entry_.id, 0, {});
        };
        addAndMakeVisible (downloadButton_);

        progressBar_.setVisible (false);
        addAndMakeVisible (progressBar_);
        updateButton();
    }

    void setDownloadProgress (float progress)
    {
        progressValue_ = static_cast<double> (progress);
        downloadButton_.setVisible (false);
        progressBar_.setVisible (true);
        repaint();
    }

    // After a download: the manager's entry, with the installed flags it now has.
    void markInstalled (const KitIndexEntry& updated)
    {
        if (updated.id == entry_.id)
            entry_ = updated;
        entry_.isInstalled = true;
        progressBar_.setVisible (false);
        updateButton();
        repaint();
    }

    void setCoverImage (const juce::Image& img) { coverImage_ = img; repaint(); }

    const juce::String& getKitId() const noexcept { return entry_.id; }

    void paint (juce::Graphics& g) override
    {
        const auto bounds = getLocalBounds().toFloat().reduced (6.0f);
        const juce::Colour cardBase = isMouseOver_ ? juce::Colour(FlamColors::Interactive)
                                                   : juce::Colour(FlamColors::Elevated);

        // Gradient fill gives the card a subtle lifted-surface feel
        FlamLookAndFeel::paintGradientFill(g, bounds,
                                            cardBase.brighter(0.06f),
                                            cardBase.darker(0.06f),
                                            8.0f);

        // Soft glow around the card border on hover
        if (isMouseOver_)
            FlamLookAndFeel::paintAccentGlow(g, bounds,
                                              juce::Colour(FlamColors::AccentBlue), 5.0f);

        g.setColour (isMouseOver_ ? juce::Colour (FlamColors::AccentBlue).withAlpha (0.5f)
                                  : juce::Colour (FlamColors::BorderSubtle));
        g.drawRoundedRectangle (bounds.reduced(0.5f), 8.0f, 1.5f);

        auto content = bounds.reduced (8.0f);
        content.removeFromBottom (36.0f); // reserved for download button

        // Cover image / recessed placeholder
        auto imgArea = content.removeFromTop (content.getHeight() * 0.45f);
        if (coverImage_.isValid())
        {
            g.drawImage (coverImage_, imgArea, juce::RectanglePlacement::centred);
        }
        else
        {
            g.setColour (juce::Colour (FlamColors::Surface));
            g.fillRoundedRectangle (imgArea, 4.0f);
            FlamLookAndFeel::paintInnerShadow(g, imgArea,
                                               juce::Colours::black.withAlpha(0.4f), 4.0f, 4.0f);
            g.setColour (juce::Colour (FlamColors::TextDisabled));
            g.setFont (FlamType::display());
            g.drawText ("FLAM", imgArea, juce::Justification::centred);
        }

        content.removeFromTop (6.0f);

        g.setColour (juce::Colour (FlamColors::TextPrimary));
        g.setFont (FlamType::labelBold());
        g.drawText (entry_.name, content.removeFromTop (17.0f), juce::Justification::centredLeft);

        g.setColour (juce::Colour (FlamColors::TextSecondary));
        g.setFont (FlamType::caption());
        if (entry_.author.isNotEmpty())
            g.drawText (entry_.author, content.removeFromTop (14.0f), juce::Justification::centredLeft);
        else
            content.removeFromTop (14.0f);

        content.removeFromTop (4.0f);

        // License badge — width derived from actual font metrics
        {
            auto row = content.removeFromTop (18.0f);
            if (entry_.license.isNotEmpty())
            {
                // 7.5px/char approximation for 12px bold; avoids deprecated getStringWidthFloat
                const float bw = std::min (row.getWidth(),
                                           (float) entry_.license.length() * 7.5f + 16.0f);
                auto badge = row.removeFromLeft (bw).reduced (0.0f, 1.0f);
                g.setColour (licenseBadgeColour (entry_.license));
                g.fillRoundedRectangle (badge, 4.0f);
                g.setColour (juce::Colours::white);
                g.setFont (FlamType::captionBold());
                g.drawText (entry_.license, badge, juce::Justification::centred);
            }
            else
            {
                g.setColour (juce::Colour (FlamColors::AccentRed).withAlpha (0.8f));
                g.setFont (FlamType::caption());
                g.drawText ("No License", row, juce::Justification::centredLeft);
            }
        }

        // Channel / sample counts
        content.removeFromTop (3.0f);
        {
            juce::String stats;
            if (!entry_.channels.isEmpty())
                stats << entry_.channels.size() << " ch";
            if (entry_.sampleCount > 0)
                stats << (stats.isEmpty() ? juce::String{} : juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  "))) << entry_.sampleCount << " samples";
            if (stats.isNotEmpty())
            {
                g.setColour (juce::Colour (FlamColors::TextDisabled));
                g.setFont (FlamType::micro());
                g.drawText (stats, content.removeFromTop (13.0f), juce::Justification::centredLeft);
            }
        }

        // "Installed" badge — top-right corner of the card, naming the installed rates
        if (entry_.isInstalled)
        {
            const auto rates = installedRates();
            const auto label = rates.isEmpty() ? juce::String ("Installed") : rates;
            const float bw = std::min (bounds.getWidth() - 8.0f, (float) label.length() * 7.0f + 30.0f);
            constexpr float bh = 20.0f;
            auto badge = juce::Rectangle<float> (bounds.getRight() - bw - 4.0f,
                                                  bounds.getY() + 4.0f, bw, bh);
            g.setColour (juce::Colour (FlamColors::AccentGreen).withAlpha (0.9f));
            g.fillRoundedRectangle (badge, 5.0f);
            g.setColour (juce::Colours::white);
            g.setFont (FlamType::captionBold());
            g.drawText (juce::String (juce::CharPointer_UTF8 ("\xe2\x9c\x93  ")) + label, badge, juce::Justification::centred);
        }
    }

    void resized() override
    {
        const auto strip = getLocalBounds().reduced (10, 6).removeFromBottom (28);
        downloadButton_.setBounds (strip);
        progressBar_.setBounds (strip);
    }

    void mouseEnter (const juce::MouseEvent&) override { isMouseOver_ = true;  repaint(); }
    void mouseExit  (const juce::MouseEvent&) override { isMouseOver_ = false; repaint(); }

private:
    // The index variant at the session rate to offer when the kit is installed only at others.
    const KitVariant* upgradeVariant() const
    {
        const int i = kitindex::sessionRateUpgrade (entry_, sessionRate_, sessionDepth_);
        return i >= 0 ? &entry_.variants[(size_t) i] : nullptr;
    }

    // "44.1 kHz", "44.1 / 48 kHz"; empty for a pre-variant install (rate unknown).
    juce::String installedRates() const
    {
        std::vector<int> rates;
        for (const auto& v : entry_.variants)
            if (v.isInstalled && ! v.isLegacy && v.sampleRate > 0
                && std::find (rates.begin(), rates.end(), v.sampleRate) == rates.end())
                rates.push_back (v.sampleRate);
        std::sort (rates.begin(), rates.end());

        juce::StringArray parts;
        for (const int r : rates)
            parts.add (kitindex::formatSampleRate (r).upToFirstOccurrenceOf (" kHz", false, false));
        return parts.isEmpty() ? juce::String() : parts.joinIntoString (" / ") + " kHz";
    }

    void updateButton()
    {
        const auto* upgrade = upgradeVariant();
        const bool canDownload = entry_.license.isNotEmpty();

        if (upgrade != nullptr)
        {
            downloadButton_.setButtonText ("Get " + kitindex::formatSampleRate (upgrade->sampleRate));
            downloadButton_.setTooltip ("Installed at " + installedRates() + "; this session runs at "
                                        + kitindex::formatSampleRate (kitindex::toWholeHz (sessionRate_))
                                        + ". The session switches to it once it is installed.");
        }
        else
        {
            downloadButton_.setButtonText ("Download");
            downloadButton_.setTooltip (canDownload ? "License: " + entry_.license
                                                    : "No license info — download disabled");
        }

        downloadButton_.setEnabled (canDownload);
        downloadButton_.setVisible (! entry_.isInstalled || upgrade != nullptr);
    }

    static juce::Colour licenseBadgeColour (const juce::String& license) noexcept
    {
        const auto l = license.toUpperCase();
        if (l.contains ("CC0") || l.contains ("PUBLIC DOMAIN"))  return juce::Colour (0xFF27AE60);
        if (l.contains ("CC-BY") || l.contains ("CC BY"))        return juce::Colour (FlamColors::AccentBlue);
        if (l.contains ("GPL"))                                   return juce::Colour (FlamColors::AccentOrange);
        if (l.contains ("MIT") || l.contains ("BSD"))            return juce::Colour (0xFF8E44AD);
        return juce::Colour (FlamColors::TextSecondary);
    }

    KitIndexEntry                     entry_;
    DownloadFn                        downloadCallback_;
    double                            sessionRate_ {0.0};
    juce::String                      sessionDepth_;
    juce::Image                       coverImage_;
    double                            progressValue_ {0.0}; // declared before progressBar_
    juce::ProgressBar                 progressBar_;
    juce::TextButton                  downloadButton_;
    bool                              isMouseOver_ {false};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (RemoteKitTileComponent)
};

// ── BrowseTabContent ───────────────────────────────────────────────────────────
// Browse tab: async grid of remote kits fetched from all configured repositories.
// Implements RepositoryManager::Listener — all callbacks arrive on the message thread.
class BrowseTabContent : public juce::Component,
                          public RepositoryManager::Listener
{
public:
    BrowseTabContent (RepositoryManager& mgr,
                      std::function<void(juce::File)> onKitInstalled,
                      std::function<KitSnapshot()> session)
        : repoManager_ (mgr)
        , kitInstalledCallback_ (std::move (onKitInstalled))
        , session_ (std::move (session))
    {
        statusLabel_.setFont (FlamType::label());
        statusLabel_.setColour (juce::Label::textColourId, juce::Colour (FlamColors::TextSecondary));
        statusLabel_.setJustificationType (juce::Justification::centred);
        statusLabel_.setText (juce::String (juce::CharPointer_UTF8 ("Fetching repository index\xe2\x80\xa6")), juce::dontSendNotification);
        addAndMakeVisible (statusLabel_);

        gridContent_ = std::make_unique<juce::Component>();
        viewport_.setViewedComponent (gridContent_.get(), false);
        viewport_.setScrollBarsShown (true, false);
        viewport_.setVisible (false);
        addAndMakeVisible (viewport_);

        repoManager_.addListener (this);

        auto kits = repoManager_.getKits();
        if (!kits.empty())
            rebuildGrid (kits);           // index already populated — render immediately
        else
            repoManager_.refreshAllIndices();  // non-blocking; repositoryRefreshed() fires later
    }

    ~BrowseTabContent() override
    {
        repoManager_.removeListener (this);
    }

    // Call when the Browse tab becomes visible if the index might be stale.
    void refreshIfStale()
    {
        const auto age = juce::Time::getCurrentTime() - lastRefreshTime_;
        if (lastRefreshTime_.toMilliseconds() == 0 || age.inMinutes() > 60)
        {
            lastFetchError_.clear();
            statusLabel_.setText (juce::String (juce::CharPointer_UTF8 ("Fetching repository index\xe2\x80\xa6")), juce::dontSendNotification);
            statusLabel_.setVisible (true);
            repoManager_.refreshAllIndices();
        }
    }

    // ── RepositoryManager::Listener ────────────────────────────────────────
    void repositoryRefreshed() override
    {
        lastRefreshTime_ = juce::Time::getCurrentTime();
        rebuildGrid (repoManager_.getKits());
    }

    void kitDownloadProgress (const juce::String& kitId, float progress) override
    {
        for (auto* t : tiles_)
            if (t->getKitId() == kitId)
                t->setDownloadProgress (progress);
    }

    void kitDownloadComplete (const juce::String& kitId, const juce::File& kitYaml) override
    {
        KitIndexEntry updated;   // the manager has marked the downloaded variant installed
        for (const auto& k : repoManager_.getKits())
            if (k.id == kitId)
                updated = k;

        for (auto* t : tiles_)
            if (t->getKitId() == kitId)
                t->markInstalled (updated);

        if (kitInstalledCallback_)
            kitInstalledCallback_ (kitYaml);
    }

    void kitDownloadFailed (const juce::String& kitId, const juce::String& error) override
    {
        juce::NativeMessageBox::showMessageBoxAsync (
            juce::MessageBoxIconType::WarningIcon,
            "Download Failed",
            "Could not download '" + kitId + "':\n" + error,
            nullptr);
    }

    void repositoryFetchFailed (const juce::String& url, const juce::String& error) override
    {
        // Accumulate errors so the final rebuildGrid can show them if no kits loaded.
        if (lastFetchError_.isEmpty())
            lastFetchError_ = "Could not reach: " + url + "\n" + error;
        else
            lastFetchError_ += "\n\nCould not reach: " + url + "\n" + error;

        statusLabel_.setText (lastFetchError_ + "\nCheck your network or Sources tab.",
                              juce::dontSendNotification);
        statusLabel_.setVisible (true);
    }

    void coverImageReady (const juce::String& kitId, const juce::Image& img) override
    {
        for (auto* t : tiles_)
            if (t->getKitId() == kitId)
                t->setCoverImage (img);
    }

    // ── Component ──────────────────────────────────────────────────────────
    void resized() override
    {
        statusLabel_.setBounds (getLocalBounds());
        viewport_.setBounds (getLocalBounds());
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (FlamColors::Background));
    }

private:
    void rebuildGrid (const std::vector<KitIndexEntry>& kits)
    {
        tiles_.clear();
        gridContent_->removeAllChildren();

        if (kits.empty())
        {
            if (lastFetchError_.isNotEmpty())
                statusLabel_.setText (lastFetchError_ + "\nCheck your network or Sources tab.",
                                       juce::dontSendNotification);
            else
                statusLabel_.setText ("No kits available.\nAdd repository URLs in the Sources tab.",
                                       juce::dontSendNotification);

            lastFetchError_.clear();
            statusLabel_.setVisible (true);
            viewport_.setVisible (false);
            return;
        }

        lastFetchError_.clear();
        statusLabel_.setVisible (false);
        viewport_.setVisible (true);

        constexpr int tileW = 200, tileH = 270, pad = 12, cols = 3;
        int row = 0, col = 0;

        // The session's rate (and, for its own kit, its depth) decide what a tile offers.
        const auto session = session_ ? session_() : KitSnapshot {};

        for (const auto& entry : kits)
        {
            const auto depth = entry.id == session.reference.kitId ? session.reference.depth : juce::String();
            auto* tile = tiles_.add (new RemoteKitTileComponent (entry,
                [this](const juce::String& id, int rate, const juce::String& variantDepth)
                {
                    if (rate > 0)
                        repoManager_.downloadKit (id, rate, variantDepth);
                    else
                        repoManager_.downloadKit (id);   // at the preferred (session) rate
                },
                session.hostSampleRate, depth));

            tile->setBounds (col * (tileW + pad) + pad,
                             row * (tileH + pad) + pad,
                             tileW, tileH);
            gridContent_->addAndMakeVisible (tile);

            repoManager_.getCoverImage (entry);   // async — fires coverImageReady() later

            if (++col >= cols) { col = 0; ++row; }
        }

        const int rows = (int) std::ceil ((float) kits.size() / cols);
        gridContent_->setSize (cols * (tileW + pad) + pad,
                               rows * (tileH + pad) + pad);
    }

    RepositoryManager&               repoManager_;
    std::function<void(juce::File)>  kitInstalledCallback_;
    std::function<KitSnapshot()>     session_;
    juce::Time                       lastRefreshTime_;
    juce::String                     lastFetchError_;

    juce::Label                          statusLabel_;
    juce::Viewport                       viewport_;
    std::unique_ptr<juce::Component>     gridContent_;
    juce::OwnedArray<RemoteKitTileComponent> tiles_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BrowseTabContent)
};

// Kit browser window — Installed | Browse | Sources tabs
class FlamAudioProcessorEditor::KitBrowserWindow : public juce::DocumentWindow
{
public:
    KitBrowserWindow (FlamAudioProcessorEditor* editor,
                      const std::vector<juce::File>& kits,
                      RepositoryManager* repoMgr)
        : DocumentWindow ("Select Drum Kit",
                          juce::Desktop::getInstance().getDefaultLookAndFeel()
                              .findColour (juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::closeButton)
        , owner (editor)
    {
        libraryPanel_ = std::make_unique<LibraryPanel> (editor, kits);

        if (repoMgr != nullptr)
        {
            browsePanel_ = std::make_unique<BrowseTabContent> (
                *repoMgr,
                [this, editor] (juce::File yaml)    // fired on the message thread
                {
                    editor->addKitToLibrary (yaml);
                    editor->scanForKits();
                    libraryPanel_->refreshKits (editor->getAvailableKits());

                    // Another rate of the session's kit: the processor switches to it when it
                    // matches the session rate, and leaves the mixer as it is.
                    const auto installed = kitindex::findInstallOf (yaml);
                    if (installed && installed->kitId == editor->audioProcessor.getKitSnapshot().reference.kitId)
                        editor->audioProcessor.rescanKitVariants();
                },
                [editor] { return editor->audioProcessor.getKitSnapshot(); });

            sourcesPanel_ = std::make_unique<RepoSourcesComponent> (*repoMgr);
        }

        tabs_ = std::make_unique<juce::TabbedComponent> (juce::TabbedButtonBar::TabsAtTop);
        tabs_->addTab ("Installed", juce::Colour (FlamColors::Surface), libraryPanel_.get(), false);
        if (browsePanel_)
            tabs_->addTab ("Browse",    juce::Colour (FlamColors::Surface), browsePanel_.get(),  false);
        if (sourcesPanel_)
            tabs_->addTab ("Sources",   juce::Colour (FlamColors::Surface), sourcesPanel_.get(), false);

        setContentNonOwned (tabs_.get(), false);
        setResizable (true, true);
        centreWithSize (720, 650);
        setVisible (true);
        setAlwaysOnTop (true);
    }

    ~KitBrowserWindow() override
    {
        // Detach before unique_ptr members are destroyed.
        clearContentComponent();
    }

    void closeButtonPressed() override
    {
        owner->kitBrowserWindow.reset();
    }

private:
    // -------------------------------------------------------------------------
    // Library tab — scrollable grid of local kit tiles
    // -------------------------------------------------------------------------
    class LibraryPanel : public juce::Component
    {
    public:
        LibraryPanel (FlamAudioProcessorEditor* editor, const std::vector<juce::File>& kits)
            : owner_ (editor)
        {
            addKitButton_ = std::make_unique<juce::TextButton> ("Add Kit from File System");
            addKitButton_->onClick = [this] {
                owner_->kitBrowserWindow.reset();
                owner_->openFileBrowser();
            };
            addAndMakeVisible (addKitButton_.get());

            viewport_ = std::make_unique<juce::Viewport>();
            content_  = std::make_unique<juce::Component>();
            viewport_->setViewedComponent (content_.get(), false);
            viewport_->setScrollBarsShown (true, false);
            addAndMakeVisible (viewport_.get());

            rebuildTiles (kits);
        }

        // Rebuild the tile grid with a fresh kit list (called after a remote download).
        void refreshKits (const std::vector<juce::File>& kits)
        {
            rebuildTiles (kits);
            resized();
        }

        void resized() override
        {
            auto area = getLocalBounds();
            addKitButton_->setBounds (area.removeFromTop (44).reduced (8, 6));
            viewport_->setBounds (area);
        }

    private:
        void rebuildTiles (const std::vector<juce::File>& kits)
        {
            // OwnedArray::clear() deletes each tile, which auto-removes it from
            // content_ via JUCE's destructor → removeFromParent() chain.
            tiles_.clear();

            constexpr int tileW = 200, tileH = 280, spacing = 16, cols = 3;
            int row = 0, col = 0;

            for (const auto& kitFile : kits)
            {
                auto* tile = new KitTileComponent (kitFile,
                    [this] (juce::File f) {
                        owner_->loadKitFromPath (f);
                        owner_->kitBrowserWindow.reset();
                    },
                    [this] (juce::File f) { confirmRemoveKit_ (f); });

                tile->setBounds (col * (tileW + spacing) + spacing,
                                 row * (tileH + spacing) + spacing,
                                 tileW, tileH);
                content_->addAndMakeVisible (tile);
                tiles_.add (tile);

                if (++col >= cols) { col = 0; ++row; }
            }

            const int rows = (int) std::ceil ((float) std::max ((size_t) 1, kits.size()) / cols);
            content_->setSize (cols * (tileW + spacing) + spacing,
                               rows * (tileH + spacing) + spacing);
        }

        void confirmRemoveKit_ (const juce::File& kitFile)
        {
            auto* ownerPtr = owner_;
            auto options = juce::MessageBoxOptions()
                .withIconType (juce::MessageBoxIconType::WarningIcon)
                .withTitle ("Remove Kit")
                .withMessage ("Are you sure you want to remove this kit from the library?\n\n"
                              "This will only remove it from the FlamKit library list.\n"
                              "The kit files will NOT be deleted from your computer.")
                .withButton ("Remove")
                .withButton ("Cancel");

            juce::AlertWindow::showAsync (options, [ownerPtr, kitFile] (int result) {
                if (result == 1)
                    ownerPtr->handleKitRemoval (kitFile);
            });
        }

        FlamAudioProcessorEditor* owner_;
        std::unique_ptr<juce::TextButton>  addKitButton_;
        std::unique_ptr<juce::Viewport>    viewport_;
        std::unique_ptr<juce::Component>   content_;
        juce::OwnedArray<KitTileComponent> tiles_;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (LibraryPanel)
    };

    // -------------------------------------------------------------------------
    // Members — tabs_ must be declared last so it's destroyed first (before
    // the panels it references are torn down).
    // -------------------------------------------------------------------------
    FlamAudioProcessorEditor*              owner;
    std::unique_ptr<LibraryPanel>          libraryPanel_;
    std::unique_ptr<BrowseTabContent>      browsePanel_;
    std::unique_ptr<RepoSourcesComponent>  sourcesPanel_;
    std::unique_ptr<juce::TabbedComponent> tabs_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (KitBrowserWindow)
};

#if JucePlugin_Build_Standalone
// Returns a gear-icon Path centered at (12,12) fitting in a 24×24 box.
// 8 teeth, flat tops, circular valley arcs, even-odd center hole.
static juce::Path buildGearPath()
{
    const float cx     = 12.0f, cy = 12.0f;
    const float outerR = 10.0f;  // tooth-tip radius
    const float innerR = 7.5f;   // valley / tooth-base radius
    const float holeR  = 3.5f;   // center hole radius
    const int   teeth  = 8;
    const float toothHalf = 0.22f; // half-angular width of each tooth (radians)

    juce::Path p;
    const float step       = juce::MathConstants<float>::twoPi / (float)teeth;
    const float startAngle = -juce::MathConstants<float>::halfPi;

    for (int i = 0; i < teeth; ++i)
    {
        const float base      = startAngle + (float)i * step;
        const float a0        = base - toothHalf;       // leading tooth edge
        const float a1        = base + toothHalf;       // trailing tooth edge
        const float nextValley = base + step - toothHalf; // next tooth's leading edge

        // Leading valley → tooth tip
        if (i == 0)
            p.startNewSubPath (cx + innerR * std::cos(a0), cy + innerR * std::sin(a0));
        else
            p.lineTo (cx + innerR * std::cos(a0), cy + innerR * std::sin(a0));

        p.lineTo (cx + outerR * std::cos(a0), cy + outerR * std::sin(a0)); // up leading face
        p.lineTo (cx + outerR * std::cos(a1), cy + outerR * std::sin(a1)); // across tooth top
        p.lineTo (cx + innerR * std::cos(a1), cy + innerR * std::sin(a1)); // down trailing face

        // Arc from trailing tooth base to next tooth's leading base
        p.addArc (cx - innerR, cy - innerR, innerR * 2.0f, innerR * 2.0f, a1, nextValley, false);
    }
    p.closeSubPath();

    // Center hole — even-odd rule (setUsingNonZeroWinding(false)) makes it transparent.
    p.addEllipse (cx - holeR, cy - holeR, holeR * 2.0f, holeR * 2.0f);
    p.setUsingNonZeroWinding (false);

    return p;
}
#endif

FlamAudioProcessorEditor::FlamAudioProcessorEditor(FlamAudioProcessor& p)
    : AudioProcessorEditor(&p)
    , audioProcessor(p)
{
    repositoryManager = std::make_unique<RepositoryManager>();

    // Apply the design system to the editor — cascades to all child components.
    setLookAndFeel(&flamLaf);

    // Title — left-aligned wordmark using the 108.1 display scale
    titleLabel.setText("FLAMKIT", juce::dontSendNotification);
    titleLabel.setFont(FlamType::display());   // 20 px bold, per typography scale
    titleLabel.setJustificationType(juce::Justification::centredLeft);
    titleLabel.setColour(juce::Label::textColourId, juce::Colour(FlamColors::TextPrimary));
    addAndMakeVisible(titleLabel);

    // Gear settings button — standalone only; hidden/no-op in plugin hosts.
#if JucePlugin_Build_Standalone
    {
        const auto gearPath = buildGearPath();

        auto makeGearDrawable = [&](juce::Colour colour) -> std::unique_ptr<juce::DrawablePath>
        {
            auto d = std::make_unique<juce::DrawablePath>();
            d->setPath (gearPath);
            d->setFill (juce::FillType (colour));
            return d;
        };

        auto normalD = makeGearDrawable (juce::Colour (FlamColors::TextSecondary));
        auto hoverD  = makeGearDrawable (juce::Colour (FlamColors::TextPrimary));
        auto downD   = makeGearDrawable (juce::Colour (FlamColors::AccentBlue));

        settingsButton = std::make_unique<juce::DrawableButton> ("settings",
                                                                  juce::DrawableButton::ImageFitted);
        settingsButton->setImages (normalD.get(), hoverD.get(), downD.get());
        // Transparent background — it's an icon in the header, not a regular button.
        settingsButton->setColour (juce::DrawableButton::backgroundColourId,
                                   juce::Colours::transparentBlack);
        settingsButton->setColour (juce::DrawableButton::backgroundOnColourId,
                                   juce::Colours::transparentBlack);
        settingsButton->setTooltip ("Audio/MIDI Settings");
        settingsButton->onClick = []() { openStandaloneAudioMidiSettings(); };
        addAndMakeVisible (*settingsButton);
    }
#endif

    // "Kit:" prefix — subdued
    kitBrowserLabel.setText("Kit:", juce::dontSendNotification);
    kitBrowserLabel.setJustificationType(juce::Justification::centredRight);
    kitBrowserLabel.setColour(juce::Label::textColourId, juce::Colour(FlamColors::TextSecondary));
    addAndMakeVisible(kitBrowserLabel);

    // Currently loaded kit name — center of header
    currentKitLabel.setText("No kit loaded", juce::dontSendNotification);
    currentKitLabel.setJustificationType(juce::Justification::centredLeft);
    currentKitLabel.setColour(juce::Label::textColourId, juce::Colour(FlamColors::TextPrimary));
    addAndMakeVisible(currentKitLabel);

    kitBrowserButton.setButtonText("Browse");
    kitBrowserButton.onClick = [this] { openKitBrowser(); };
    addAndMakeVisible(kitBrowserButton);

    drumPadsGroup.setText("Drum Pads");

    // Create full-width tabbed interface
    mixerTabs = std::make_unique<juce::TabbedComponent>(juce::TabbedButtonBar::TabsAtTop);

    // Tab 1: Drum Pads (full width)
    mainTab = std::make_unique<MainTabComponent>(&drumPadsGroup, &drumPads);
    mixerTabs->addTab("Main", juce::Colour(FlamColors::Surface), mainTab.get(), false);

    // Tab 2: Mixer (full width)
    if (auto* mixer = audioProcessor.getMixer())
    {
        perChannelMixerPanel = std::make_unique<MixerPanel>(*mixer);
        mixerTabs->addTab("Mixer", juce::Colour(FlamColors::Surface), perChannelMixerPanel.get(), false);
    }

    addAndMakeVisible(mixerTabs.get());

    setupDrumPads();

    setSize(1200, 700);
    setResizable(true, true);
    setResizeLimits(800, 500, 2400, 1400);

    // The processor chooses and loads the kit (restored session or the default); the editor
    // just shows its state and follows its changes.
    scanForKits();
    audioProcessor.addChangeListener(this);
    refreshFromProcessor();
    startTimerHz(4);
}

FlamAudioProcessorEditor::~FlamAudioProcessorEditor()
{
    stopTimer();
    audioProcessor.removeChangeListener(this);
    setLookAndFeel(nullptr);
}

void FlamAudioProcessorEditor::changeListenerCallback(juce::ChangeBroadcaster*)
{
    refreshFromProcessor();
}

void FlamAudioProcessorEditor::timerCallback()
{
    if (audioProcessor.getKitWarningSerial() != shownWarningSerial)
        refreshFromProcessor();
}

void FlamAudioProcessorEditor::refreshFromProcessor()
{
    // Read before the snapshot, so a change between the two is seen again on the next tick.
    shownWarningSerial = audioProcessor.getKitWarningSerial();
    const auto snapshot = audioProcessor.getKitSnapshot();
    const auto kitName = snapshot.reference.getDisplayName();

    juce::String text;
    auto colour = juce::Colour(FlamColors::TextPrimary);

    switch (snapshot.status)
    {
        case KitStatus::None:
            text = "No kit loaded";
            break;
        case KitStatus::Loading:
            text = "Loading " + kitName + "...";
            colour = juce::Colour(FlamColors::TextSecondary);
            break;
        case KitStatus::Loaded:
            text = snapshot.kit != nullptr ? snapshot.kit->name : kitName;
            if (snapshot.reference.isVariant() && snapshot.reference.sampleRate > 0)
                text << juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  "))
                     << kitindex::formatSampleRate (snapshot.reference.sampleRate);
            break;
        case KitStatus::Missing:
            text = "Kit missing: " + kitName;
            colour = juce::Colour(FlamColors::AccentRed);
            break;
        case KitStatus::Failed:
            text = "Kit failed to load: " + kitName;
            colour = juce::Colour(FlamColors::AccentRed);
            break;
    }

    // Low-key notes in the tooltip: a variant playing at another rate than the session's (only
    // that rate is installed), and an offline render that went ahead without the kit.
    juce::String tooltip = snapshot.error.isNotEmpty() ? snapshot.error : snapshot.reference.path;
    const int sessionRate = kitindex::toWholeHz(snapshot.hostSampleRate);
    if (snapshot.status == KitStatus::Loaded && snapshot.reference.isVariant() && sessionRate > 0
        && snapshot.reference.sampleRate > 0 && snapshot.reference.sampleRate != sessionRate)
        tooltip << "\nInstalled at " << kitindex::formatSampleRate(snapshot.reference.sampleRate)
                << "; the session runs at " << kitindex::formatSampleRate(sessionRate)
                << ". The Browse tab offers the " << kitindex::formatSampleRate(sessionRate) << " variant.";
    if (snapshot.warning.isNotEmpty())
    {
        tooltip = snapshot.warning + "\n" + tooltip;
        if (snapshot.status == KitStatus::Loaded || snapshot.status == KitStatus::Loading)
            colour = juce::Colour(FlamColors::AccentOrange);
    }

    currentKitLabel.setText(text, juce::dontSendNotification);
    currentKitLabel.setColour(juce::Label::textColourId, colour);
    currentKitLabel.setTooltip(tooltip);

    // Downloads from the browser fetch the variant the session plays.
    if (repositoryManager != nullptr && snapshot.hostSampleRate > 0.0)
        repositoryManager->setPreferredSampleRate(snapshot.hostSampleRate);

    // While a kit loads, keep the previous pads and strips; the processor is about to replace them.
    if (snapshot.status == KitStatus::Loading)
        return;

    if (snapshot.kit != currentKit)
    {
        currentKit = snapshot.kit;
        updateDrumPadsFromKit();
    }

    if (snapshot.generation != shownMixerGeneration)
    {
        shownMixerGeneration = snapshot.generation;
        if (perChannelMixerPanel)
            perChannelMixerPanel->refreshChannels();
    }
}

void FlamAudioProcessorEditor::paint(juce::Graphics& g)
{
    // Base background
    g.fillAll(juce::Colour(FlamColors::Background));

    // Header — subtle top-to-bottom gradient for depth
    auto headerBounds = getLocalBounds().removeFromTop(100).toFloat();
    FlamLookAndFeel::paintGradientFill (g, headerBounds,
        juce::Colour (FlamColors::Surface).brighter (0.06f),
        juce::Colour (FlamColors::Surface));

    // Single-pixel white sheen at the very top (premium gloss feel)
    g.setColour (juce::Colours::white.withAlpha (0.04f));
    g.fillRect (headerBounds.removeFromTop (1.0f));

    // 2 px accent bar at the bottom of the header
    g.setColour (juce::Colour (FlamColors::AccentBlue).withAlpha (0.7f));
    g.fillRect (headerBounds.removeFromBottom (2.0f));
}

void FlamAudioProcessorEditor::resized()
{
    auto bounds = getLocalBounds();

    // 100px header: first 50px = title row, next 50px = kit row
    auto headerArea = bounds.removeFromTop(100).reduced(16, 0);

    // Title row: FLAMKIT wordmark on left; gear settings button on right (standalone only)
    auto titleRow = headerArea.removeFromTop(50);
#if JucePlugin_Build_Standalone
    if (settingsButton)
        settingsButton->setBounds (titleRow.removeFromRight(44).withSizeKeepingCentre(28, 28));
#endif
    titleLabel.setBounds(titleRow.removeFromLeft(140));

    // Kit row: "Kit:" | kit name | [Browse] button
    auto kitRow = headerArea.removeFromTop(44);
    kitBrowserLabel.setBounds(kitRow.removeFromLeft(36));
    kitRow.removeFromLeft(6);
    kitBrowserButton.setBounds(kitRow.removeFromRight(80).withSizeKeepingCentre(80, 28));
    kitRow.removeFromRight(8);
    currentKitLabel.setBounds(kitRow);

    // Remaining area: content / tabs
    bounds.removeFromTop(2); // gap below header border
    if (mixerTabs)
        mixerTabs->setBounds(bounds.reduced(0));
}

void FlamAudioProcessorEditor::setupDrumPads()
{
    // Initial setup - will be populated when a kit is loaded
    updateDrumPadsFromKit();
}

void FlamAudioProcessorEditor::updateDrumPadsFromKit()
{
    // Clear existing pads
    drumPads.clear();

    // If we have a loaded kit, create pads from its drum pieces
    if (currentKit && !currentKit->pieces.empty())
    {
        for (const auto& piece : currentKit->pieces)
        {
            auto* pad = new DrumPad(piece.name, piece.midiNote,
                [this](int note, float velocity) { triggerDrumPad(note, velocity); });
            drumPads.add(pad);
            if (mainTab)
                mainTab->addAndMakeVisible(pad);
        }
    }
    else
    {
        // No kit loaded - show placeholder message or empty grid
        // For now, we'll just leave it empty
    }

    // Trigger a relayout
    if (mainTab)
        mainTab->resized();
}

void FlamAudioProcessorEditor::triggerDrumPad(int midiNote, float velocity)
{
    audioProcessor.getEngine()->triggerNote(midiNote, velocity, 0);
}

void FlamAudioProcessorEditor::scanForKits()
{
    // Kit list from the shared settings file (no directory scanning); missing kits are skipped.
    availableKits = KitSettings::getLibraryKits();
}

void FlamAudioProcessorEditor::openKitBrowser()
{
    if (kitBrowserWindow != nullptr)
        return;

    kitBrowserWindow = std::make_unique<KitBrowserWindow>(this, availableKits, repositoryManager.get());
}

void FlamAudioProcessorEditor::onRemoteKitInstalled(const juce::File& kitYaml)
{
    addKitToLibrary(kitYaml);
    scanForKits();
    loadKitFromPath(kitYaml);
}

void FlamAudioProcessorEditor::openFileBrowser()
{
    // Don't open multiple browsers
    if (fileBrowserWindow != nullptr)
        return;

    // Create and show file browser window
    fileBrowserWindow = std::make_unique<FileBrowserWindow>(this);
}

void FlamAudioProcessorEditor::handleKitRemoval(const juce::File& kitFile)
{
    // Use MessageManager to safely defer the window destruction
    juce::MessageManager::callAsync([this, kitFile]() {
        // Close the browser window
        kitBrowserWindow.reset();

        // Remove from library
        removeKitFromLibrary(kitFile);

        // Rescan and reopen
        scanForKits();
        openKitBrowser();
    });
}

void FlamAudioProcessorEditor::addKitToLibrary(const juce::File& kitFile)
{
    auto kitPath = kitFile.getFullPathName();

    // Check if already in library
    for (const auto& existingKit : availableKits)
    {
        if (existingKit.getFullPathName() == kitPath)
            return; // Already exists
    }

    // Add to in-memory list
    availableKits.push_back(kitFile);

    // Persist to settings
    saveKitList();
}

void FlamAudioProcessorEditor::removeKitFromLibrary(const juce::File& kitFile)
{
    // Remove from available kits list
    availableKits.erase(
        std::remove(availableKits.begin(), availableKits.end(), kitFile),
        availableKits.end()
    );

    // Persist to settings
    saveKitList();

    // If the removed kit is the session's kit, switch to the first remaining kit (if any).
    const auto snapshot = audioProcessor.getKitSnapshot();
    const bool isCurrentKit = snapshot.file == kitFile
                           || snapshot.reference.path == kitFile.getFullPathName();

    if (isCurrentKit && !availableKits.empty())
        loadKitFromPath(availableKits[0]);
}

void FlamAudioProcessorEditor::saveKitList()
{
    KitSettings::setLibraryKits(availableKits);
}

void FlamAudioProcessorEditor::loadKitFromPath(const juce::File& kitFile)
{
    if (kitFile.existsAsFile() && kitFile.getFileName() == "flamkit.yaml")
    {
        // The processor parses, loads and configures the mixer on its own worker thread, then
        // notifies us (changeListenerCallback) to update the label, pads and mixer strips.
        audioProcessor.loadKit(kitFile);

        // Default kit for the next new instance. Never consulted when a session is restored.
        KitSettings::setLastLoadedKit(kitFile);
    }
}

} // namespace flam