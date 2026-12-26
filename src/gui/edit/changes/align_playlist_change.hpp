// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <map>
#include <string>

#include "domain/playlist_sync.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Every path more than one playlist or folder spells, per library on the
// stick, as the scan saw it: path -> library ("rekordbox", "onelibrary",
// "engine") -> how many spell it. Read without writing to the stick
// (export.pdb parsed, exportLibrary.db and m.db from copies, #110). A
// library whose catalog is missing or cannot be read is left out.
using PlaylistTwins = std::map<std::string, std::map<std::string, int>>;
PlaylistTwins twinnedPlaylistPaths(const QString &pioneerRoot, const QString &enginePath);

// Makes one playlist hold the same tracks in every library on the stick
// as it does in the library the user chose (domain::alignTo): rows added
// to and taken out of the others' copies of that playlist, each library
// by its own writer. export.pdb's entries are appended to its last page
// (#62); a page without room refuses the whole change. OneLibrary gains
// only what rekordbox's copy will hold, so the two stay level. A library
// that lacks the playlist (an alignment with `create`) gets it made first,
// through the same code as Browse's CreatePlaylistChange, unless it has
// one by Save. `referenceTitles` are the playlist's titles from the top
// level down as the reference library has them: Engine builds a folder it
// lacks from them, so a title with a "/" stays one playlist (#327; a
// stopgap for #324's playlist path type). Without them a library that
// lacks the folder refuses the create.
class AlignPlaylistChange : public PendingChange
{
public:
    AlignPlaylistChange(QString pioneerRoot, QString enginePath, std::string playlist, std::string reference,
                        std::vector<domain::PlaylistAlignment> alignments, int itemCountHint,
                        std::map<std::string, int> twinsAtScan = {}, std::vector<std::string> referenceTitles = {},
                        std::int64_t scannedEngineId = 0);

    static QString idFor(const std::string &playlist);

    QString id() const override;
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // #443: asks the stick as it is at Save what Library Health's check
    // asks (heldBackFromFollowing). Held back by now, apply() leaves the
    // playlist alone, writes nothing for it and says why in the summary.
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    bool notesWhyLeftAlone() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_playlist;
    std::string m_reference;
    std::vector<domain::PlaylistAlignment> m_alignments;
    int m_itemCountHint = 1;
    // Libraries that had several playlists at the path when the scan
    // computed the alignments (twinnedPlaylistPaths): their members may be
    // the union of both, whatever an earlier change of the save left.
    std::map<std::string, int> m_twinsAtScan;
    std::vector<std::string> m_referenceTitles;
    // Playlist.id of the Engine playlist the scan planned from when the
    // titles named one of several that spell the path, else 0: the save
    // refuses when the titles name another one by then (#324).
    std::int64_t m_scannedEngineId = 0;
    // Why the check would hold the playlist back now, from beforeSave().
    QString m_heldAtSave;
};

}  // namespace seabass::gui
