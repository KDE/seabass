// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No new `ToolTip.visible: hovered` on a Control (#382). Control.hovered is false whenever
// Qt.styleHints.useHoverEffects is false (the offscreen platform on the Mac reports it so), and a tooltip bound to it
// then never shows: the picker's did not. A HoverHandler (`ToolTip.visible: someHover.hovered`) does not depend on that
// hint. The sites that exist today are counted per file and may only go down; a new one fails here, and a fixed one
// makes the baseline stale, so lower it.

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

static bool isIdentifierChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The ids declared by the HoverHandlers (and HoverHandler-like items) of a file: the first `id: x` after each
// "HoverHandler".
static std::set<std::string> handlerIds(const std::string &text)
{
    std::set<std::string> ids;
    for (std::size_t at = text.find("HoverHandler"); at != std::string::npos; at = text.find("HoverHandler", at + 1)) {
        const std::size_t open = text.find('{', at);
        const std::size_t idAt = text.find("id:", at);
        if (open == std::string::npos || idAt == std::string::npos || idAt > open + 200) {
            continue;
        }
        std::size_t i = idAt + 3;
        while (i < text.size() && text[i] == ' ') {
            ++i;
        }
        std::string id;
        while (i < text.size() && isIdentifierChar(text[i])) {
            id += text[i++];
        }
        ids.insert(id);
    }
    return ids;
}

// How many `ToolTip.visible:` lines bind to a `hovered` that is not a HoverHandler's.
static int controlHoveredTooltips(const std::string &text)
{
    const std::set<std::string> ids = handlerIds(text);
    int count = 0;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        const std::size_t colon = line.find("ToolTip.visible:");
        if (colon == std::string::npos) {
            continue;
        }
        const std::string expr = line.substr(colon + 16);
        bool flagged = false;
        for (std::size_t at = expr.find("hovered"); at != std::string::npos && !flagged; at = expr.find("hovered", at + 1)) {
            const std::size_t end = at + 7;
            if (end < expr.size() && isIdentifierChar(expr[end])) {
                continue;
            }
            if (at == 0 || !isIdentifierChar(expr[at - 1])) {
                if (at > 0 && expr[at - 1] == '.') {
                    std::size_t b = at - 1;
                    std::string id;
                    while (b > 0 && isIdentifierChar(expr[b - 1])) {
                        id.insert(id.begin(), expr[--b]);
                    }
                    flagged = ids.count(id) == 0;
                } else {
                    flagged = true;
                }
            }
        }
        count += flagged ? 1 : 0;
    }
    return count;
}

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path qmlRoot = sourceDir / "src" / "gui" / "qml";
    if (!fs::is_directory(qmlRoot)) {
        std::cerr << "FAIL: " << qmlRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }
    std::map<std::string, int> found;
    std::size_t files = 0;
    std::size_t withHandler = 0;
    for (const auto &entry : fs::recursive_directory_iterator(qmlRoot)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".qml") {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        std::stringstream buffer;
        buffer << in.rdbuf();
        const std::string text = buffer.str();
        ++files;
        withHandler += text.find("HoverHandler") != std::string::npos ? 1 : 0;
        const int n = controlHoveredTooltips(text);
        if (n > 0) {
            found[seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir))] = n;
        }
    }
    if (files == 0 || withHandler == 0) {
        std::cerr << "FAIL: scanned " << files << " QML files, " << withHandler << " with a HoverHandler; the scan looked in the wrong place.\n";
        return 1;
    }

    // Today's count per file (157): lower an entry when a site moves to a HoverHandler.
    const std::map<std::string, int> baseline = {
        {"src/gui/qml/AboutPage.qml", 1},
        {"src/gui/qml/AlignCuePointsPage.qml", 5},
        {"src/gui/qml/AlignCueTile.qml", 1},
        {"src/gui/qml/BackupsPage.qml", 5},
        {"src/gui/qml/BeatGridsWaveformsPage.qml", 12},
        {"src/gui/qml/CleanupPage.qml", 4},
        {"src/gui/qml/CoverArtPage.qml", 2},
        {"src/gui/qml/CueOffsetsSection.qml", 4},
        {"src/gui/qml/CueOriginsPage.qml", 5},
        {"src/gui/qml/CueOriginsSection.qml", 1},
        {"src/gui/qml/CuesAtZeroPage.qml", 3},
        {"src/gui/qml/DuplicatesPage.qml", 4},
        {"src/gui/qml/ExportPlaylistPage.qml", 1},
        {"src/gui/qml/ImportPromptPage.qml", 1},
        {"src/gui/qml/JunkCuePage.qml", 3},
        {"src/gui/qml/LibraryConsistencyPage.qml", 3},
        {"src/gui/qml/LibrarySourceToggle.qml", 2},
        {"src/gui/qml/MatchingPage.qml", 9},
        {"src/gui/qml/MetadataBackupPage.qml", 5},
        {"src/gui/qml/MetadataRestorePage.qml", 6},
        {"src/gui/qml/PendingDeletionsPage.qml", 1},
        {"src/gui/qml/PlayerBar.qml", 2},
        {"src/gui/qml/PlaylistDiffPage.qml", 2},
        {"src/gui/qml/PlaylistPickerCombo.qml", 1},
        {"src/gui/qml/PlaylistRowDelegate.qml", 1},
        {"src/gui/qml/PlaylistSummaryPopup.qml", 1},
        {"src/gui/qml/PlaylistSyncPage.qml", 2},
        {"src/gui/qml/RecordingsPage.qml", 2},
        {"src/gui/qml/RekordboxExportSyncPage.qml", 12},
        {"src/gui/qml/RestoreStickBackupPage.qml", 1},
        {"src/gui/qml/RowSizeSlider.qml", 1},
        {"src/gui/qml/SampleRatesPage.qml", 1},
        {"src/gui/qml/ScanPage.qml", 5},
        {"src/gui/qml/SettingsPage.qml", 1},
        {"src/gui/qml/StarRating.qml", 1},
        {"src/gui/qml/StickBackupPage.qml", 2},
        {"src/gui/qml/SyncPage.qml", 9},
        {"src/gui/qml/TrackCommentEditor.qml", 1},
        {"src/gui/qml/TrackDetailPage.qml", 1},
        {"src/gui/qml/TrackDragItem.qml", 3},
        {"src/gui/qml/TrackRingFullscreen.qml", 1},
        {"src/gui/qml/TrackTimeLabel.qml", 1},
        {"src/gui/qml/TrackWaveformCard.qml", 2},
        {"src/gui/qml/WaveformZoomPopup.qml", 2},
        {"src/gui/qml/common/AppHeaderButtons.qml", 3},
        {"src/gui/qml/common/AppHeaderOverlay.qml", 1},
        {"src/gui/qml/common/BackBreadcrumb.qml", 1},
        {"src/gui/qml/common/EditSessionHost.qml", 1},
        {"src/gui/qml/common/InfoButton.qml", 1},
        {"src/gui/qml/common/MetadataListToolbar.qml", 3},
        {"src/gui/qml/common/MetadataTrackDelegate.qml", 1},
        {"src/gui/qml/common/PassiveProgress.qml", 1},
        {"src/gui/qml/common/PlayableCover.qml", 1},
        {"src/gui/qml/common/SaveOverlayButton.qml", 1},
        {"src/gui/qml/common/StickHeaderRow.qml", 2},
        {"src/gui/qml/common/TransferResultFrame.qml", 2},
        {"src/gui/qml/preferences/PreferencesDisplay.qml", 3},
        {"src/gui/qml/preferences/PreferencesSystem.qml", 3},
    };

    int failures = 0;
    for (const auto &[file, n] : found) {
        const auto it = baseline.find(file);
        const int allowed = it == baseline.end() ? 0 : it->second;
        if (n > allowed) {
            std::cerr << "FAIL: " << file << ": " << n << " `ToolTip.visible: hovered` on a Control (baseline " << allowed
                      << "); use a HoverHandler: `HoverHandler { id: h }` and `ToolTip.visible: h.hovered`\n";
            ++failures;
        }
    }
    for (const auto &[file, allowed] : baseline) {
        const auto it = found.find(file);
        const int n = it == found.end() ? 0 : it->second;
        if (n < allowed) {
            std::cerr << "FAIL: " << file << " has " << n << " now, baseline says " << allowed << "; lower the baseline.\n";
            ++failures;
        }
    }
    int total = 0;
    for (const auto &[file, n] : found) {
        total += n;
        std::cout << file << " " << n << "\n";
    }
    std::cout << "total " << total << "\n";
    return failures == 0 ? 0 : 1;
}
