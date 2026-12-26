// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Stray Cues' Stage Removing All leaves every row of an audio file with a
// hot cue crowded into its first two seconds (#447). "The same file" is
// the folded path every other count on the page uses: two libraries that
// spell one path differently (case, Unicode form) name one file, and two
// rows without any path are two files, not one.

#include "domain/junk_cue.hpp"
#include "gui/library_consistency_controller.hpp"

#include <QGuiApplication>

#include <iostream>
#include <string>
#include <vector>

using seabass::domain::CuePoint;
using seabass::domain::JunkCueIssue;
using seabass::domain::Track;
using seabass::gui::LibraryConsistencyController;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failed;
    }
}

Track track(const std::string &format, const std::string &sourceId, const std::string &filePath)
{
    Track t;
    t.format = format;
    t.sourceId = sourceId;
    t.filePath = filePath;
    t.title = sourceId;
    return t;
}

// A memory cue at 0:00: the kind Stage Removing All takes.
JunkCueIssue atZero(const Track &t)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = 0.0;
    return {t, cue, "at 0:00"};
}

// A hot cue crowded into the first two seconds: the kind it leaves.
JunkCueIssue crowded(const Track &t)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = 2;
    cue.positionMs = 1500.0;
    return {t, cue, "crowded into the first two seconds"};
}

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    if (!seabass::domain::isJunkCue(atZero(track("rekordbox", "x", "/x")).cue)
        || seabass::domain::isJunkCue(crowded(track("rekordbox", "x", "/x")).cue)) {
        std::cerr << "FAIL: precondition: a cue at 0:00 is junk and one at 1.5 s is not" << std::endl;
        return 1;
    }

    // One file, spelled one way by rekordbox and another by OneLibrary
    // (decomposed accent, other case), plus an unrelated Engine track.
    {
        LibraryConsistencyController controller;
        const Track rekordbox = track("rekordbox", "11", "/Volumes/STICK/Contents/Caf\xC3\xA9.mp3");
        const Track oneLibrary = track("onelibrary", "21", "/Volumes/STICK/contents/Cafe\xCC\x81.mp3");
        const Track other = track("engine", "31", "/Volumes/STICK/Engine Library/Music/Other.mp3");
        controller.junkCuesModel()->appendIssues(
            {atZero(rekordbox), crowded(rekordbox), atZero(oneLibrary), atZero(other)});
        check(controller.removeAllCueCount() == 1,
              "only the other track's cue goes; OneLibrary's row of the crowded file stays, got "
                  + std::to_string(controller.removeAllCueCount()));
        check(controller.removeAllLeavesCueCount() == 3,
              "the crowded file's three rows are left, got " + std::to_string(controller.removeAllLeavesCueCount()));
    }

    // Two tracks without a path: one has crowded hot cues, the other only
    // a cue at 0:00, and that one is not the first's file.
    {
        LibraryConsistencyController controller;
        const Track crowdedTrack = track("onelibrary", "41", "");
        const Track plainTrack = track("onelibrary", "42", "");
        controller.junkCuesModel()->appendIssues({atZero(crowdedTrack), crowded(crowdedTrack), atZero(plainTrack)});
        check(controller.removeAllCueCount() == 1,
              "the pathless track with a cue at 0:00 alone goes, got " + std::to_string(controller.removeAllCueCount()));
        check(controller.removeAllLeavesCueCount() == 2,
              "only the crowded pathless track is left, got " + std::to_string(controller.removeAllLeavesCueCount()));
    }

    if (failed == 0) {
        std::cout << "junk_cue_file_key_test: all checks passed" << std::endl;
    }
    return failed == 0 ? 0 : 1;
}
