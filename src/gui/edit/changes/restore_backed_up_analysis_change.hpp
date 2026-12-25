// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "domain/cue_origins.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/analysis_backup.hpp"

namespace seabass::gui
{

// Metadata Restore's beat grids and waveforms (#149), one track: the
// analysis of each library a Metadata Backup kept (MetadataStore::
// analysisFor()), put back on the stick in a save, so the save backs up
// every file it writes first and Undo Last Save takes it all back.
// Staged by the Restore Metadata page once beat grids and waveforms are
// chosen there, ahead of the track's cues: analysis files that are gone
// are there again when the cues are written into them.
//
// - rekordbox and OneLibrary: the analysis files the row of that library
//   names now (`analyzePath`), planned and written by
//   local::planAnlzPutBack() and writeAnlzFilesAllOrNothing(): the kept
//   sections with the stick's cue lists and its PPTH, every file of the
//   set or none; a file the record left out on purpose (partsNotKept:
//   detailed waveforms turned off, or one that could not be read) stays as
//   the stick has it, and the log says so. Then the rows' tempo, as kept,
//   where the row's tempo now is its grid's
//   (RestoreRowTempoOnlyWhereItFollowsTheGrid); the key is left as it is.
// - Engine: each row of `engineRows` through LibdjinteropEngineCueWriter::
//   putBackAnalysis(): the grid as kept (never moved), the mark of Engine's
//   rekordbox import (#50) and the row's cues as every grid write leaves
//   them, the row's bpm and key only where they still follow its analysis,
//   the overview file before the columns.
// - After the commit, the analysis ledger keeps a library's grid only
//   where the grid put back is the one it records as Seabass's, and the
//   beat grid ledger (Copy Beat Grids) loses its line for the track where
//   Engine's grid is not the one it records any more.
//
// Left whole, nothing written, where a grid put back would move the beat
// from under a cue point set on today's grid, or that cannot be told
// (#453, restoredGridFinding()), unless setGridOverCuesAnswered(); the
// summary names the track and why.
//
// Refused whole, nothing written, a plain reason in the log, where:
// - the audio file's size is not the one the analysis was kept for, or
//   that size is not known (RestoreOntoAnotherAudioSize);
// - the stick has a file of a set the backup has not and did not leave
//   out on purpose (RefuseWhereBackupLacksAPart), Engine's overview file
//   included;
// - the analysis path given is not one a row of its library names for
//   the file now, or two libraries' rows name one set and their backups
//   differ;
// - Engine's rows for the file are not the ones staged, or the writer
//   refuses one.
class RestoreBackedUpAnalysisChange : public PendingChange
{
public:
    struct Analysis
    {
        infrastructure::local::BackedUpAnalysis analysis;
        // rekordbox and onelibrary: the .DAT the track's row of that
        // library names now, "/PIONEER/USBANLZ/.../ANLZ0000.DAT".
        std::string analyzePath;
        // Reads `analysis` (whose `library` is set already) when the save
        // comes to it, so a staged stick does not hold every track's
        // waveforms in memory; nullopt with *error refuses the track. Empty:
        // `analysis` is whole.
        std::function<std::optional<infrastructure::local::BackedUpAnalysis>(std::string *error)> load;
    };

    // `audioFile`: the file on the stick, absolute (UTF-8); `stickPath`:
    // its place from the stick's root, "/Contents/...". `engineRows`: the
    // Engine rows of the file, which an engine analysis goes back on.
    // `cuesAlsoRestored`: the same restore puts the cues back, so a set
    // whose files are gone gets the kept cue lists too.
    RestoreBackedUpAnalysisChange(std::string audioFile, std::string stickPath, QString stickRoot, QString pioneerRoot,
                                  QString enginePath, std::vector<Analysis> analyses,
                                  std::vector<std::int64_t> engineRows, QString title, int itemCountHint = 1,
                                  bool cuesAlsoRestored = false);

    static QString idFor(const std::string &stickPath);

    // The cue points a grid put back is measured against (#453), on
    // rekordbox's timeline: where the same save restores the cues too,
    // where they will be once it is done.
    struct CuesAfterRestore
    {
        // The list rekordbox's libraries get; nullopt: the set's as it is.
        std::optional<std::vector<domain::CuePoint>> rekordbox;
        // Each Engine row's, by id; a row not listed: its own as they are.
        std::map<std::int64_t, std::vector<domain::CuePoint>> engine;
        // The cue points the backup kept with the grid: the grid's own,
        // not measured where a row has one at the same place.
        std::vector<domain::CuePoint> gridsOwn;
    };
    void setCuesAfterRestore(CuesAfterRestore cues) { m_cuesAfter = std::move(cues); }
    // "Restore the grid anyway": also where the backup's grid would move the
    // beat from under a cue point set on today's grid, or that cannot be
    // told. Otherwise the track's whole analysis stays, and the save says
    // why. Only the row's own control sets it.
    void setGridOverCuesAnswered(bool answered) { m_gridOverCuesAnswered = answered; }
    bool gridOverCuesAnswered() const { return m_gridOverCuesAnswered; }

    // The track's cue origins from the same backup: files put back may
    // bring cues Seabass had moved, and the record of where they were
    // first goes on the stick before them (#241), where it has none.
    void setBackedUpCueOrigins(std::optional<domain::BackedUpCueOrigins> origins) { m_cueOrigins = std::move(origins); }

    QString id() const override;
    // The track, as RestoreMetadataChange says it: a cancel lets its cues
    // and its analysis both land, or neither.
    QStringList unitKeys() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    std::string ledgerStickRoot() const;
    std::string ledgerKey() const;

    std::string m_audioFile;
    std::string m_stickPath;
    QString m_stickRoot;
    QString m_pioneerRoot;
    QString m_enginePath;
    std::vector<Analysis> m_analyses;
    std::vector<std::int64_t> m_engineRows;
    QString m_title;
    int m_itemCountHint = 1;
    bool m_cuesAlsoRestored = false;
    std::optional<domain::BackedUpCueOrigins> m_cueOrigins;
    CuesAfterRestore m_cuesAfter;
    bool m_gridOverCuesAnswered = false;
};

}  // namespace seabass::gui
