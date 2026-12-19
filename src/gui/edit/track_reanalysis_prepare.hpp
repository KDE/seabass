// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/track_import_prepare.hpp"

namespace seabass::gui
{

// Analyse again: the tracks of a playlist, analysed by Seabass from their
// audio files on the stick; or one track, from its row's menu.
struct ReanalysisRequest
{
    // The stick, as a page knows it; either may be empty.
    QString rekordboxPath;
    QString enginePath;
    // The playlist by its path ("Folder/List"), as the libraries name it;
    // empty for the whole library (Browse's "All tracks"): every track of
    // the stick, each once however many playlists hold it.
    std::string playlist;
    // Its titles from the top level down: another playlist can have the
    // same path (#324). Empty: not known, and refused where two have it.
    std::vector<std::string> playlistTitles;
    // One track instead of a playlist: its audio file as the rows name it
    // (absolute, UTF-8). Every row of that file in every library is the
    // track, whatever playlists hold it; `playlist` is then not read.
    std::string filePath;
    // Of the playlist's tracks only these, by audio file; empty for all.
    std::set<std::string> onlyFiles;
    // The person agreed that analysis files that cannot be read are set
    // aside and made new (ReanalyseTrackChange::setReplacesUnreadable()).
    bool replaceUnreadable = false;
    ImportAnalyser analyser;
    int analysisJobs = 2;
    // A track whose cue moves are all under this many ms has them follow
    // the new grid without being asked (its change's switch starts on);
    // 0 asks about every track.
    int cueFollowThresholdMs = 0;
};

struct PreparedReanalysis
{
    // Why nothing can be analysed on this stick at all, in words for the
    // person. Empty otherwise.
    std::string refusal;
    // One change per track that took a new analysis, in playlist order.
    std::vector<std::shared_ptr<ReanalyseTrackChange>> changes;
    // The playlist's tracks (each file once), and those left as they are
    // with the reason, by file.
    int tracks = 0;
    std::vector<LeftOut> leftAlone;
    // Those of `leftAlone` that only an analysis file that cannot be read
    // keeps out, by audio file: analysed with `replaceUnreadable`.
    std::vector<std::string> unreadable;
    // Those of `changes`, by audio file, whose rows in the Pioneer libraries (rekordbox, OneLibrary) name no analysis file: the
    // change gives Engine's row its analysis and leaves those rows as they are (#153).
    std::vector<std::string> pioneerWithoutFiles;
};

// Reads the stick's libraries, finds every file the playlist holds in any
// of them (with no playlist named, every file of the libraries; with a
// file named, that file alone, refused when no library lists it), and
// analyses each one whose audio is on the stick (analyseFiles(),
// so the import's progress reports and cancel hold). A track is left as it
// is, with its reason, when its file is missing, is of another size than
// its rows record (not the file they describe), cannot be decoded, cannot
// be read to its end (damaged_audio.hpp: an analysis of part of it would
// take the place of one of the whole track; not when the stick's analysis
// ledger already records the track as unreadable from a point at or before
// that, its analysis being itself of the readable part, #191), has no grid
// in the analysis, is an MP3
// whose lead-in cannot be read (its grid has no known place on rekordbox's
// timeline), or has no analysis in any library to replace; and, before its
// audio is analysed, when a row of another audio file in either rekordbox
// library names one of its analysis files (#176, sharedWithAnotherTrack():
// the reason names that track), as the save would leave it alone, or when one
// of its analysis files is missing while the library naming it holds cues
// (#288: the save keeps that library as it is, and a new grid written to
// another library would leave those cue points off their beats). The analyser's
// key goes with the change, for the rows that name no key, and so does
// the plan for its cues on the old grid, switched on when it follows on
// its own under the request's threshold.
//
// A stick with a library that is there and cannot be read is refused: a
// track's analysis belongs in every library of a stick.
//
// Reads the stick and writes nothing: not for the GUI thread. Throws
// application::OperationCancelled on a cancel.
PreparedReanalysis prepareReanalysis(const ReanalysisRequest &request, const application::CancellationToken &cancel,
                                     const ImportProgressSink &progress = {});

}  // namespace seabass::gui
