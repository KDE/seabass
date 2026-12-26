// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "application/use_cases/carry_cues_to_new_grid.hpp"
#include "application/use_cases/restored_grid_over_cues.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"

namespace seabass::gui
{

// Browse's Restore original analysis, one track: the analysis rekordbox
// and the player made of it, kept on the stick when Analyse again first
// replaced it, put back in every library that has one kept. Staged per
// track by OriginalAnalysisController for the tracks of a playlist;
// nothing is written until the save.
//
// rekordbox's two libraries: the kept analysis files
// (local/kept_rekordbox_analysis_file.hpp) go back by
// rekordbox::restoreAnlzAnalysis(): every section the original had, as it
// had it, with the cue lists of the files as they are now; a .2EX that
// Analyse again made where the track had none is taken away again. Then
// every row of each rekordbox library that names the file now gets the
// tempo and key kept for that library (the first kept row's), the key by
// its name through the library's own "find or make the key row" path,
// never by the kept id, which a new export can give to another key. A
// library none of whose kept rows is one of its rows now (a new export
// renumbered them) keeps its rows' tempo and key, and the log says so,
// as it says how many rows were not there when the original was kept.
// Engine:
// the player's own analysis goes back by
// LibdjinteropEngineCueWriter::restoreEngineAnalysis(), the beat grid
// ledger's line for the track taken out after the commit, only where
// Analyse again kept it: the kept entry's record names it
// (KeptRekordboxRecord::engineKept) and the player's kept analysis is
// still that one. One Beat Grids & Waveforms kept is that page's to put
// back (Restore Engine's Analysis): Engine keeps the grid it has, and the
// save's summary says where its way back is.
//
// Left alone whole, nothing written, a plain reason in the log and the
// save's summary, when:
// - the audio file is not the one the analysis was kept for (another
//   size, or not there: the size decides, as the analysis ledger's
//   classifyAnalysis() decides it);
// - the kept files do not belong to the track any more: its rows name
//   other analysis files now (prepareAnalysisRestore() leaves such a
//   track out before it is staged), or the .DAT names another audio file
//   than the kept one did (an export reused the folder);
// - a row of another audio file, in export.pdb or exportLibrary.db, names
//   one of the analysis files to be put back (rowOfAnotherFileNaming():
//   another file by the keyed lookups that find the track's own rows):
//   that track's grid and waveform would change with this one's and its
//   tempo and key would not. The summary names both tracks
//   (prepareAnalysisRestore() leaves such a track out before it is staged;
//   this is the same check at the save, which a row added since meets);
// - the kept entry's record is missing or cannot be read: Seabass cannot
//   tell its own grids from one changed since;
// - the grid in any of the track's kept .DAT files is neither one Seabass
//   wrote (isSeabassRekordboxGrid(): the record's, any analysis ledger
//   entry's, or any record's) nor that file's kept original's: it was
//   changed outside Seabass since, and that is never written over
//   (prepareAnalysisRestore() leaves such a track out before it is
//   staged; this is the same check at the save);
// - Engine's row changed since Seabass wrote it (the player analysed it
//   again, or the DJ moved or locked the grid), or what is kept of it is
//   damaged or of another row;
// - what is kept cannot be read;
// - a kept tempo or key cannot be written (a name the library cannot
//   store, a key row that cannot be placed).
// Everything that can refuse is asked before the first write: export.pdb's
// rows are edited in memory before the analysis files are written, and
// committed after them.
//
// Cue points that Analyse again moved with the grid would sit off the
// grid put back. The kept entry records each cue Analyse again moved, and
// from where to where (KeptCueMove); those, and only those, are offered
// the move back (setMoveCues(), setMoveCuesByThreshold(), as
// ReanalyseTrackChange's), and only where they still are where Analyse
// again put them (cueMovesBack()): each goes back to the place it had, no
// grid planned. A cue set or changed since stays where it is, and so does
// every cue where Analyse again moved none (declined or refused): then no
// move is offered at all. Each library is matched on its own (rekordbox's
// set, DeviceLibrary's with OneLibrary's kept in step, and Engine's rows).
// Cue points follow the grid of their own library: where a library's grid
// goes back, its moved cues go back with it; where Engine keeps the grid
// it has (the player's analysis kept is Copy Beat Grids', or none was
// kept), Engine's cues stay where Analyse again put them, on that grid.
// The libraries then hold different cue points, as they hold different
// grids, and the save's summary says so: which library went back, which
// stayed and why, and in each library whether the cue points went back,
// stayed though moved (not where Analyse again put them any more), or
// stayed off the restored grid as they were not moved back. Each sentence
// is made of what this save did. The summary has one note per distinct
// outcome with the number of tracks; the log has each track's.
// With the switch on, a track whose rekordbox cue points cannot go back
// (rekordboxCuesCannotGoBack(): DeviceLibrary's and OneLibrary's rows
// hold different cue points, two rows of one library do, or an analysis
// file a row names cannot be read) is refused whole, nothing written and
// the kept entry kept, and the summary says why and that restoring it with
// the switch off puts the grid back without its cue points. The review
// knows the first two before the save (CueReview::cuesCannotMove) and
// keeps the switch off; with the switch off the restore goes ahead and the
// summary says the moved cue points no longer sit on the restored grid.
// With the switch on, a track with an Engine row whose grid goes back and
// whose cue blobs are damaged is refused whole too (#276): nothing written,
// the kept entry kept, and the summary names the track.
//
// What is kept is taken away only for what went back. rekordbox's entry
// goes once rekordbox's analysis is back, unless the player's analysis
// Analyse again kept with it could not go back to its row: then the entry
// stays, its record naming that analysis and its Engine cue moves, only
// the moves of rekordbox's cues that went back taken out of it. The
// player's analysis kept by Copy Beat Grids and its beat grid ledger line
// are never touched here: Restore Engine's Analysis needs nothing else.
//
// Every file written is read back and compared before it is believed.
// After the save landed: the analysis ledger's entry for the track is
// taken out when every library that held Seabass's analysis got its
// original back, or loses the grid of the library that did; the kept
// entries are taken away in the save itself, backed up first, so Undo
// Last Save puts them back with the analysis. Restoring twice is safe:
// the second finds nothing kept and leaves the track alone.
// The moves back of the cue points `library` ("rekordbox", "engine") of a
// kept entry records Analyse again moved, as a plan: each from where
// Analyse again put it to where it was. With `cues`, only those of them
// still where it put them: the same kind, pad and loop-ness, the place and
// a loop's end each within application::CueMoveMinimumMs (the libraries
// store cues to the millisecond or finer, and Analyse again calls a
// smaller difference no move), each move matched to one cue and each cue
// to one move, the nearest pairs first. A move whose cue would go back
// onto another cue of the same kind and loop-ness (within the same
// tolerance, as the cues will be after the moves) is not made, and
// `blocked` (when given) counts it. With no cues, every one recorded.
application::CueGridPlan cueMovesBack(const std::vector<infrastructure::local::KeptCueMove> &moves,
                                      const std::string &library, const std::vector<domain::CuePoint> &cues,
                                      int *blocked = nullptr);
// `cues` with every recorded move of `library` that cueMovesBack() makes
// taken back to where it was; nullopt when none is.
std::optional<std::vector<domain::CuePoint>> cuesMovedBack(const std::vector<infrastructure::local::KeptCueMove> &moves,
                                                           const std::string &library,
                                                           const std::vector<domain::CuePoint> &cues,
                                                           int *blocked = nullptr);
// Why the cue points Analyse again moved in rekordbox's libraries cannot
// go back, for the person, or empty when they can: an analysis file a row
// names cannot be read (`unreadable`), two rows of one library hold
// different cue points, or DeviceLibrary's rows hold other cue points than
// OneLibrary's. `deviceLibrary` and `oneLibrary`: the cue points of each
// row of the file, per library. The words fit one track and many.
std::string rekordboxCuesCannotGoBack(const std::vector<std::vector<domain::CuePoint>> &deviceLibrary,
                                      const std::vector<std::vector<domain::CuePoint>> &oneLibrary, bool unreadable);

class RestoreAnalysisChange : public PendingChange
{
public:
    // `audioFile`: the file on the stick, absolute (UTF-8); `stickPath`:
    // its place from the stick's root, "/Contents/...". `keptDatPaths`:
    // the .DAT paths of the kept rekordbox analysis, as the rows spell
    // them, when there is one; `engineKept`: the player's analysis of an
    // Engine row of the file is kept. `title`/`artist` for the log.
    RestoreAnalysisChange(std::string audioFile, std::string stickPath, QString stickRoot, QString pioneerRoot,
                          QString enginePath, std::vector<std::string> keptDatPaths, bool engineKept, QString title,
                          QString artist, int itemCountHint);

    static QString idFor(const std::string &stickPath);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList unitKeys() const override;
    QStringList formatsTouched() const override;
    // The kept originals it puts back: Free Up Space leaves them while it
    // is staged (#471).
    QStringList stickPlacesNeeded() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;
    std::vector<RekordboxWrite> rekordboxWrites() const override;

    // What the review shows: the grid Seabass left (old), the kept one
    // (new), both on rekordbox's timeline, the track's cues and the plan.
    struct CueReview
    {
        std::vector<double> oldBeats;
        std::vector<double> newBeats;
        std::vector<domain::CuePoint> cues;
        application::CueGridPlan plan;
        double oldBpm = 0.0;
        // The moves not offered: another cue is where the cue would go.
        int blocked = 0;
        // The kept analysis is the one that was on the stick before, its
        // maker unknown (KeptRekordboxRecord::originKnown).
        bool originUnknown = false;
        // Why the cue points Analyse again moved in rekordbox's libraries
        // cannot go back, as the review can tell (rekordboxCuesCannotGoBack());
        // empty when they can. The switch then stays off.
        std::string cuesCannotMove;
        // A track the dialog shows no cue switch for (cueSwitchShown()):
        // the original grid against the cue points as they are on the
        // stick, measured while preparing (#453). Not GoesIn: the dialog
        // lists the track with its own tick, "Restore the beat grid
        // anyway", off until the person ticks it.
        application::RestoredGridFinding overCues;
    };
    void setCueReview(CueReview review) { m_cueReview = std::move(review); }
    const CueReview &cueReview() const { return m_cueReview; }
    // As ReanalyseTrackChange's switch: off by default; the person's
    // choice stays theirs; the threshold rule's otherwise.
    void setMoveCues(bool move) { m_cueSwitch.store(move ? OnByPerson : OffByPerson); }
    void setMoveCuesByThreshold(bool follows, int thresholdMs)
    {
        m_cueSwitch.store(follows && thresholdMs > 0 ? thresholdMs : OffByRule);
    }
    bool moveCues() const { return isOn(m_cueSwitch.load()); }
    bool moveCuesChosen() const
    {
        const int now = m_cueSwitch.load();
        return now == OnByPerson || now == OffByPerson;
    }
    int movesOnTheirOwnUnderMs() const { return std::max(m_cueSwitch.load(), 0); }
    // The dialog shows the track's cue switch, one the person can set:
    // cue points Analyse again moved, and they can go back. Its switch off
    // is the person's choice to keep them where they are, the grid going
    // back under them unmeasured. Every other track is measured (#453).
    bool cueSwitchShown() const { return !m_cueReview.plan.moves.empty() && m_cueReview.cuesCannotMove.empty(); }
    // "Restore the beat grid anyway" (#453), for a track the dialog listed
    // with it (CueReview::overCues): the grid goes back where it would
    // leave cue points off the beat, or that cannot be told, as far as the
    // dialog said; more cue points off the beat at the save than it said
    // leave the track all the same.
    void setRestoreGridAnyway(bool anyway) { m_gridAnyway.store(anyway); }
    bool restoreGridAnyway() const { return m_gridAnyway.load(); }

    const std::string &audioFile() const { return m_audioFile; }
    const std::string &stickPath() const { return m_stickPath; }
    bool restoresRekordbox() const { return !m_keptDatPaths.empty(); }
    bool restoresEngine() const { return m_engineKept; }

private:
    std::vector<std::string> anlzFilesOf(const std::string &datPath) const;
    std::string ledgerStickRoot() const;
    std::string ledgerKey() const;

    std::string m_audioFile;
    std::string m_stickPath;
    QString m_stickRoot;
    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<std::string> m_keptDatPaths;
    bool m_engineKept = false;
    QString m_title;
    QString m_artist;
    int m_itemCountHint = 1;
    CueReview m_cueReview;
    static constexpr int OffByRule = 0;
    static constexpr int OnByPerson = -1;
    static constexpr int OffByPerson = -2;
    static bool isOn(int cueSwitch) { return cueSwitch > 0 || cueSwitch == OnByPerson; }
    std::atomic<int> m_cueSwitch{OffByRule};
    std::atomic<bool> m_gridAnyway{false};
    std::optional<RekordboxWrite> m_written;
};

}  // namespace seabass::gui
