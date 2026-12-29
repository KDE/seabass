// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changed_since_chosen.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "domain/playlist_sync.hpp"
#include "gui/edit/changes/analysis_folder_move.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "domain/tracks_in_no_playlist.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "domain/junk_cue.hpp"
#include "domain/library_consistency.hpp"
#include "domain/playlist_names.hpp"
#include "domain/track_scope.hpp"
#include "application/use_cases/find_accent_respellings.hpp"
#include "domain/moved_files.hpp"
#include <set>

#include "infrastructure/engine/engine_analysis_state.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "gui/qt_progress_reporter.hpp"

namespace seabass::gui
{

class ArtworkRescueSources;

class LibraryEditSession;

// Read-only Qt list model over the LibraryConsistencyIssues
// LibraryConsistencyController last computed, across every present
// catalog at once (see the controller's own class comment).
class LibraryConsistencyIssueListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by LibraryConsistencyController; not constructible from QML")

    // QAbstractListModel gives QML no row count of its own: rowCount() is
    // an override with a default argument, so it is not invokable, and a
    // page binding to `model.count` reads undefined and assigns 0 without
    // complaint. That is not hypothetical -- LibraryHealthHubPage's entire
    // summary was built on `issues.count` and reported a clean library
    // however many problems the scan found.
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Roles {
        KindRole = Qt::UserRole + 1,
        FormatRole,  // "rekordbox", "engine", or "onelibrary", which catalog this issue is in
        SurvivorRole,  // {sourceId, title, artist, filePath}, or an empty map when there's no survivor
        BrokenTracksRole,  // QVariantList of {sourceId, title, artist, filePath}
        CueMergeNeededRole,
        CuesCannotBeLinedUpRole,
        HeldBackRole,
        CopiesRole,
        // This issue's repair/deletion is staged in the edit session.
        StagedRole,
        StagedDescriptionRole,
        // A save left this repair alone, changed on the stick since it was
        // chosen (#425): Stage All Safe Repairs leaves it out.
        ChangedSinceChosenRole,
    };

    explicit LibraryConsistencyIssueListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void clear();
    // Adds one format's worth of freshly-scanned issues to whatever's
    // already shown, how the progressive, per-format scan builds up the
    // combined view instead of replacing it each time (see
    // LibraryConsistencyController::scanNextPendingFormat()).
    void appendIssues(std::vector<domain::LibraryConsistencyIssue> issues);
    // Replaces one specific issue's own entry in place, used right
    // after a per-item repair/delete so that one row updates without
    // disturbing every other format's already-shown results the way a
    // full clear()+appendIssues() rescan would.
    void removeIssueAt(int index);
    const std::vector<domain::LibraryConsistencyIssue> &issues() const { return m_issues; }
    void setStaged(int index, bool staged, const QString &description);
    void chooseCopy(int index, int copy);
    void clearStaged();
    int count() const { return static_cast<int>(m_issues.size()); }

    // --- repairs whose choice no longer stands (#425) ------------------
    // Known by every row of the issue, over every scan. Not of a staged
    // one, which was chosen again.
    bool changedSinceChosen(int index) const;
    void markChangedSinceChosen(int index);
    void forgetChangedSinceChosen(int index);
    void clearChangedSinceChosen();
    // Repairable and marked: what Stage All Safe Repairs leaves out.
    int repairableChangedSinceChosen() const;

signals:
    void countChanged();

private:
    QStringList markKeysAt(int index) const;
    void repaintChangedSinceChosen();

    ChangedSinceChosen m_changed;
    std::vector<domain::LibraryConsistencyIssue> m_issues;
    std::vector<QString> m_stagedDescriptions;  // empty = not staged; parallel to m_issues

public:
    // Repairable rows nobody has staged yet, but for those marked as
    // changed: what "Stage All Safe Repairs" would actually do if pressed.
    int repairableUnstaged() const;

private:
};

// Read-only Qt list model over the JunkCueIssues LibraryConsistencyController
// last found, a memory cue sitting at position 0 on some track (see
// domain::JunkCueFinder's own doc comment for why only memory, not hot,
// cues count). Same progressive per-format population as
// LibraryConsistencyIssueListModel above, and populated by the same scan.
class JunkCueIssueListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by LibraryConsistencyController; not constructible from QML")

    // QAbstractListModel gives QML no row count of its own: rowCount() is
    // an override with a default argument, so it is not invokable, and a
    // page binding to `model.count` reads undefined and assigns 0 without
    // complaint. That is not hypothetical -- LibraryHealthHubPage's entire
    // summary was built on `issues.count` and reported a clean library
    // however many problems the scan found.
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Roles {
        FormatRole = Qt::UserRole + 1,  // "rekordbox", "engine", or "onelibrary"
        TitleRole,
        ArtistRole,
        // Same brokenTrackToMap() shape LibraryConsistencyIssueListModel's
        // own survivor/brokenTracks roles already use (sourceId, title,
        // artist, filePath, artworkPath, durationMs, cues) -- everything
        // TrackWaveformCard needs, for the memory-cue section to show one
        // instead of a bare title/artist line.
        TrackRole,
        StagedRole,  // this cue's removal is staged in the edit session
        ReasonRole,      // why this cue is in the list, in the row's own words
        PositionMsRole,  // where the cue this row is about actually sits
        // Which cue: "Memory cue" or "Hot cue 3". A track with two stray
        // cues has two rows, alike in every other column; without this
        // they read as one row listed twice, and the second flipping with
        // the first (one change per track) read as a bug.
        CueLabelRole,
        // True on the first row of a track, false on the rows of the same
        // track that follow it: the rows of one track sit together, and
        // the page draws the followers as continuation rows, with no tick
        // of their own, since the tick on the first stages them all.
        FirstOfTrackRole,
    };

    explicit JunkCueIssueListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void clear();
    void appendIssues(std::vector<domain::JunkCueIssue> issues);
    // Removes one row with no write, "Ignore" is just "stop showing me
    // this in the current view," not a persisted dismissal.
    void removeAt(int index);
    const std::vector<domain::JunkCueIssue> &issues() const { return m_issues; }
    void setStaged(int index, bool staged);
    bool isStaged(int index) const
    {
        return index >= 0 && static_cast<std::size_t>(index) < m_staged.size() && m_staged[static_cast<std::size_t>(index)];
    }
    void clearStaged();
    int count() const { return static_cast<int>(m_issues.size()); }
    // The audio file a row is on, as one key for every library: the path
    // folded by application::normalizedPathKey (case, separators, Unicode
    // form), and a row without a path is a file of its own.
    static std::string fileKeyOf(const domain::Track &track);
    // The tracks those rows are on, each audio file once: the same cue is
    // a row in every library that holds it (rekordbox, OneLibrary,
    // Engine), so the row count overstates how much is wrong.
    Q_INVOKABLE int trackCount() const;

signals:
    void countChanged();

private:
    std::vector<domain::JunkCueIssue> m_issues;
    std::vector<bool> m_staged;  // parallel to m_issues

public:
    // Rows nobody has staged yet: what "Remove All" would still do.
    int unstagedCount() const;

private:
};

// Result of a background scan task for one format, see
// LibraryConsistencyController::scanNextPendingFormat(). Built entirely
// on a worker thread, no access to the controller.
// One playlist that differs between the libraries, with what matching it
// to each library would do (domain::alignTo), already trimmed to what
// can be written: no OneLibrary addition that rekordbox's copy of the
// playlist would not also hold.
struct PlaylistFinding
{
    domain::PlaylistDifference difference;
    // Of its unsureTracks, those with both files on the stick: nothing is
    // missing there for Library Health to settle (#475).
    int twoFiles = 0;
    std::map<std::string, std::vector<domain::PlaylistAlignment>> byReference;
    // Additions left out per reference, for the page to say so.
    std::map<std::string, int> leftOutByReference;
    // Why it cannot be followed yet: a conflict over its folder (#411).
    QString heldBy;
    // Libraries with several playlists at this path when the scan read
    // them (twinnedPlaylistPaths): the change refuses on them even when an
    // earlier change of the save leaves one.
    std::map<std::string, int> twinsAtScan;
    // References whose alignments were computed from the one Engine
    // playlist the reference's titles name, not from the union of the
    // Engine playlists that spell the path, with that playlist's id
    // (#324): Engine's twins in twinsAtScan do not apply to those plans,
    // and the save refuses unless it finds that very playlist.
    std::map<std::string, std::int64_t> enginePlannedById;
    // The playlist's titles from the top level down in each reference
    // whose alignments create it somewhere, or whose Engine plan came from
    // one Engine playlist (enginePlannedById), when exactly one node there
    // spells it: what a library lacking its folder builds that folder
    // from, and what the save finds the one Engine playlist by (#327;
    // a stopgap for #324's playlist path type).
    std::map<std::string, std::vector<std::string>> titlesByReference;
    // Per reference, the Pioneer libraries where following it fills the
    // folder's "<name> tracks" playlist, made with the folder where they
    // are missing (#361): what the page says before Save.
    std::map<std::string, std::vector<std::string>> tracksChildByReference;
    // Not empty: a conflict (#411), saying why and what the user can do.
    // Nothing else of the finding is filled but its name, and nothing is
    // offered or staged for it.
    QString conflict;
    // Not empty: one playlist in different folders (#421), in place of the
    // rows for its places. Following a library moves the others' there;
    // nothing else of the finding is filled but its name.
    std::optional<MovedPlaylist> moved;
};

// One bar for the whole scan (#58): what each leg will announce, counted
// before the first read from the catalogs' own row counts
// (LibraryCatalogCache::plannedUnits() for the reads, the audits' own
// per-row loops on top). The first leg counts it and hands it back in
// its result; the legs after it continue the same bar at their offset.
// `known` is false when a catalog could not be counted, and the bar is
// then indeterminate for the whole scan rather than wrong.
struct ScanChainPlan
{
    QStringList formats;
    std::vector<size_t> unitsPerLeg;
    bool known = false;

    size_t total() const;
    size_t offsetOf(const QString &format) const;
    size_t unitsOf(const QString &format) const;
    bool empty() const { return formats.isEmpty(); }
};

// One path the catalogs name and no file answers to, with the files that
// may be it (#103), and whether the catalogs could be pointed at its one
// candidate instead (empty) or why not (export.pdb's fixed spans, see
// relinkRefusalFor()). Decided at scan time, since it reads export.pdb.
struct MovedFileEntry
{
    domain::MovedFileFinding finding;
    std::string relinkRefusal;
};

struct DamagedAnalysisTrack
{
    std::string filePath;
    std::string title;
    std::string artist;
    bool audioThere = false;  // else it cannot be analysed again
};

struct LibraryConsistencyScanResult
{
    // Filled by the first leg, which counts for the chain; empty after.
    ScanChainPlan plan;
    std::vector<domain::LibraryConsistencyIssue> issues;
    std::vector<domain::JunkCueIssue> junkCues;
    // This format's own playlist membership tally, unfiltered by
    // whatever TrackScope playlistName below scoped `issues`/`junkCues`
    // to -- computed before that filtering, same "picking a playlist
    // never shrinks the picker's own list of choices" convention
    // SyncController's own playlistNames/playlistTrackCounts follow. One
    // format's worth only; LibraryConsistencyController::onScanFinished()
    // merges each format's contribution into the running cross-catalog
    // union as the progressive per-format scan completes.
    domain::PlaylistNames playlists;
    // The playlist the scan is limited to, with what this leg and the ones
    // before it saw of it: the next leg goes on from here, so a playlist of
    // another library that only reads the same is found out too.
    std::optional<domain::TrackScope> scope;
    // Engine only: which tracks' cover art a player can actually find.
    // Engine's own "import rekordbox library" leaves art pointing at a
    // path on the importing computer, which no player has.
    infrastructure::engine::ArtworkAudit artwork;
    // Engine only: rows that do not say their sample rate, and what
    // their files said when asked during the same pass.
    infrastructure::engine::SampleRateAudit sampleRates;
    // Engine only: how many tracks the player will analyse on first load
    // (#38). One count query, no file reads.
    infrastructure::engine::AnalysisStateAudit analysisState;
    // rekordbox only: the art this catalog holds per audio file, which
    // the Engine pass after it uses to rebuild an Engine copy that is
    // gone or empty. Every scan starts with rekordbox, so it is there by
    // the time Engine asks.
    infrastructure::engine::ArtworkSourceByTrackFile artSources;
    // Engine only: where covers this library has lost can be found again
    // (tags, stick backups). Shared with the repair that follows.
    std::shared_ptr<ArtworkRescueSources> rescue;
    // The last leg only, once every catalog is in the cache: playlists
    // that differ between the libraries, and Engine entries naming no
    // track (#61).
    std::vector<PlaylistFinding> playlistFindings;
    std::vector<infrastructure::engine::DanglingPlaylistEntries> danglingPlaylistEntries;
    // Engine entries naming a track the player cannot resolve them to (its
    // origin uuid is not theirs).
    std::vector<infrastructure::engine::UnresolvedPlaylistEntries> unresolvedPlaylistEntries;
    bool playlistsChecked = false;
    std::string playlistsError;
    // The same pass: files no library has in any playlist.
    domain::NoPlaylistScan noPlaylist;
    // The OneLibrary leg: rows whose cue table holds cues their analysis
    // file does not (#57, domain::auditCueTables).
    domain::CueTableAudit cueTables;
    bool cueTablesChecked = false;
    std::string cueTablesError;
    // The rekordbox and OneLibrary legs: tracks with cue points that could
    // not be read out of their analysis file (#363).
    std::vector<DamagedAnalysisTrack> damagedAnalysis;
    // Track files that could not be looked at, each with why.
    std::vector<std::pair<std::string, std::string>> uncheckedFiles;
    // Track files whose name a Mac cannot tell from another or cannot open
    // (#477), each with why.
    std::vector<std::pair<std::string, std::string>> namesInDoubt;
    // Rows no file answers to while the stick has one that differs only in
    // how an accented letter is written (#501): not called missing.
    std::vector<domain::Track> otherAccentForm;
    // The last leg only: every leg's such rows, judged against all of the
    // stick's libraries.
    std::vector<application::AccentRespelling> accentNames;
    std::string accentNamesError;
    // The last leg, full depth only (#551): tracks whose analysis files are
    // not in the folder their path gives.
    std::vector<MisplacedAnalysis> misplacedAnalysis;
    bool analysisFoldersChecked = false;
    std::string analysisFolderError;
    // Rows whose path could not be read: "<format>/<row id>" and what to
    // say of it.
    std::vector<std::pair<std::string, std::string>> unreadEntries;
    // The last leg only: rows whose file is gone, paired with the files
    // on the stick no catalog names (#103, domain::findMovedFiles). The
    // walk of the stick happens only when some row is missing.
    std::vector<MovedFileEntry> movedFiles;
    bool movedFilesChecked = false;
    std::string movedFilesError;
    // The last leg too: what interrupted imports left under the stick's
    // Contents folder (track_import::findImportLeftovers). Read only.
    std::vector<infrastructure::track_import::ImportLeftover> importLeftovers;
    std::string importLeftoverStickRoot;
    bool importLeftoversChecked = false;
    std::string importLeftoversError;
    QString errorMessage;
    bool cancelled = false;  // stopped via cancelScan(); nothing else is set
};

// Finds catalog rows whose backing audio file is missing and, where a
// healthy same-catalog duplicate exists, repairs them: merges any cues
// the broken row(s) have onto the survivor (if it doesn't already have
// them), then removes the broken row via that format's own existing
// track-removal primitive. Works across all three catalogs at once,
// scan() finds every format actually present on the stick and scans them
// one after another, adding each format's results to the shared list as
// soon as that format finishes rather than waiting for all three (see
// scanNextPendingFormat()). Every issue carries its own format (read off
// the domain::Track objects it holds, every reader already tags each
// track with the catalog it came from), so repairAll()/repairOne()/
// deleteOrphan() dispatch to the right writer per issue rather than
// assuming one format for the whole list.
//
// Repairs and removals are staged, not written: each button stages one
// PendingChange per issue/cue in the library's LibraryEditSession (the
// first one takes the edit lock), rows show it, and the page's Save
// writes them; a row whose change reached the stick disappears. The
// per-writer staleness guard (RekordboxCueWriter/OneLibraryCueWriter
// etc., each constructed fresh at save time) is what catches "the stick
// changed underneath us."
//
// A row with no healthy survivor anywhere (Kind::Missing) is never
// auto-repaired. There's nothing to consolidate onto. OneLibrary rows
// in that state can be deleted manually via deleteOrphan() (safe,
// independent of anything else); rekordbox/Engine have no equivalent
// "delete with no replacement, clear playlist memberships instead of
// reassigning them" primitive yet, so those stay informational only
// ("re-add via Rekordbox/Engine software"), deleteOrphan() is a no-op
// for them. A Kind::Conflict issue is never auto-resolved either (the
// whole point is that guessing would be wrong). LibraryConsistencyPage
// .qml offers manual resolution for those via CleanupController's own
// existing two-track-merge feature instead of anything in this class.
class LibraryConsistencyController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

public:
    // How much of the stick one scan reads. Full is Library Health's scan:
    // every check this class has. CuesOnly is the stray-cue pages': the
    // catalogs, their cues and the two stray-cue finders, and nothing
    // else. No cover-art, analysis or sample-rate audit, no file-presence
    // check (the missing-file issues), no import-prompt read. The sample-rate audit alone opens every Engine
    // track's file whose row lacks a rate, which on a full USB stick is
    // minutes spent on something those pages never show.
    enum ScanDepth {
        Full,
        CuesOnly,
    };
    Q_ENUM(ScanDepth)

private:
    // Takes effect from the next scan() on, including the rescans after a
    // save, which keep the depth the page set.
    Q_PROPERTY(ScanDepth scanDepth READ scanDepth WRITE setScanDepth NOTIFY scanDepthChanged)
    // What the running leg is doing right now, in the words of whatever
    // reports it ("Scanning Engine tracks", "Checking sample rates").
    // scanCurrent/scanTotal count this phase: each phase starts its own
    // total, so a page shows a counted bar through every audit rather
    // than a bar that sweeps, or sits full, while a stick is read.
    Q_PROPERTY(QString scanPhase READ scanPhase NOTIFY scanPhaseChanged)
    Q_PROPERTY(seabass::gui::LibraryConsistencyIssueListModel *issues READ issuesModel CONSTANT)
    Q_PROPERTY(seabass::gui::JunkCueIssueListModel *junkCues READ junkCuesModel CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // True while the read-only scan runs (never during a write): it can
    // be stopped via cancelScan(), which also drops the formats still
    // queued, after which scanCancelled() fires.
    Q_PROPERTY(bool scanCancellable READ scanCancellable NOTIFY busyChanged)
    // Mirrors the session: true while a save is writing to the stick.
    Q_PROPERTY(bool writing READ writing NOTIFY writingChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY canUndoChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY issuesChanged)
    // Per check, because the page shows them per check: one number beside
    // the buttons that staged it. The total above is what the Save button
    // and the leave guard ask for.
    Q_PROPERTY(int stagedIssueCount READ stagedIssueCount NOTIFY issuesChanged)
    Q_PROPERTY(int stagedJunkCueCount READ stagedJunkCueCount NOTIFY issuesChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString scanningFormat READ scanningFormat NOTIFY scanningFormatChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    Q_PROPERTY(int repairableCount READ repairableCount NOTIFY issuesChanged)
    // Rows waiting for the person to say which copy to keep (#449).
    Q_PROPERTY(int chooseCount READ chooseCount NOTIFY issuesChanged)
    // What the "do all of it" buttons have left to do. Distinct from the
    // counts above, which say what the check found: a button that has
    // staged everything it can offer is a button with nothing behind it,
    // and it should look like one.
    Q_PROPERTY(int unstagedRepairableCount READ unstagedRepairableCount NOTIFY issuesChanged)
    // Safe repairs that Stage All leaves out, changed on the stick since
    // they were chosen (#425).
    Q_PROPERTY(int changedRepairableCount READ changedRepairableCount NOTIFY issuesChanged)
    Q_PROPERTY(int unstagedJunkCueCount READ unstagedJunkCueCount NOTIFY issuesChanged)
    // What "Remove All" would stage now, and the unstaged rows it leaves
    // to be staged one by one: those of a track with hot cues crowded into
    // its first two seconds (#447), a guess it does not make for anyone.
    Q_PROPERTY(int removeAllCueCount READ removeAllCueCount NOTIFY issuesChanged)
    Q_PROPERTY(int removeAllLeavesCueCount READ removeAllLeavesCueCount NOTIFY issuesChanged)
    // The stick itself, before anything about its library: a filesystem
    // the kernel has set read-only takes every write down with it.
    Q_PROPERTY(bool stickReadOnly READ stickReadOnly NOTIFY stickHealthChanged)
    // What is wrong with the stick itself, in the words of the Home badge
    // (MediaController::troubleWord): "", "switch", "filesystem", "worn".
    Q_PROPERTY(QString stickTrouble READ stickTrouble NOTIFY stickHealthChanged)
    Q_PROPERTY(bool repairingFilesystem READ repairingFilesystem NOTIFY stickHealthChanged)
    Q_PROPERTY(QString filesystemMessage READ filesystemMessage NOTIFY stickHealthChanged)
    Q_PROPERTY(int artworkTracksWithArt READ artworkTracksWithArt NOTIFY artworkChanged)
    Q_PROPERTY(int artworkReadableCount READ artworkReadableCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkUnreadableCount READ artworkUnreadableCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkRepairableCount READ artworkRepairableCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkImportedCount READ artworkImportedCount NOTIFY artworkChanged)
    // Links whose number has a picture here that may be another song's, and
    // no other copy (ImportedPathCoverUnknown, #641): left as they are.
    Q_PROPERTY(int artworkCoverUnknownCount READ artworkCoverUnknownCount NOTIFY artworkChanged)
    // Links a player follows to another picture than rekordbox has for the
    // song (ImportedPathOtherCover). Always 0 for now, see there.
    Q_PROPERTY(int artworkOtherCoverCount READ artworkOtherCoverCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkMissingFileCount READ artworkMissingFileCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkEmptyFileCount READ artworkEmptyFileCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkBrokenRowCount READ artworkBrokenRowCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkEmptyInDatabaseCount READ artworkEmptyInDatabaseCount NOTIFY artworkChanged)
    Q_PROPERTY(int artworkLeftAloneCount READ artworkLeftAloneCount NOTIFY artworkChanged)
    // Covers a Denon player shows and Engine DJ on a computer does not:
    // the path the player's own rekordbox import wrote, which resolves
    // on every Engine OS player and nowhere else (ArtworkStorage::
    // ImportedPathOnPlayer). Not a fault; embedPlayerOnlyArtwork() makes
    // them self-contained for anyone who wants that.
    Q_PROPERTY(int artworkPlayerOnlyCount READ artworkPlayerOnlyCount NOTIFY artworkChanged)
    // Of those, the ones rekordbox's list has nothing to compare with, or
    // another picture for.
    Q_PROPERTY(int artworkNotComparedCount READ artworkNotComparedCount NOTIFY artworkChanged)
    // How many embedPlayerOnlyArtwork() would copy: the ones known to show
    // the song's cover, and of the others those with a cover in the song.
    Q_PROPERTY(int artworkPlayerOnlyToCopyCount READ artworkPlayerOnlyToCopyCount NOTIFY artworkChanged)
    // The label those covers depend on: the stick's own, as the audit
    // read it. A player shows them only while the stick keeps it.
    Q_PROPERTY(QString artworkPlayerOnlyLabel READ artworkPlayerOnlyLabel NOTIFY artworkChanged)
    Q_PROPERTY(int artworkUncheckedCount READ artworkUncheckedCount NOTIFY artworkChanged)
    Q_PROPERTY(QString artworkError READ artworkError NOTIFY artworkChanged)
    // Why some stick backups could not be searched for covers; empty when
    // all could.
    Q_PROPERTY(QString artworkBackupProblem READ artworkBackupProblem NOTIFY artworkChanged)
    // Tracks whose Engine row does not say what sample rate they are, and
    // how many of those the files themselves can answer for. Engine turns
    // every cue position into a time with this number, so a missing one
    // is every cue on that track being placed by a guess.
    // #38: what the player will have to analyse. Advice only, so there
    // is no staged/fixable counterpart -- see the header of
    // engine_analysis_state.hpp for why Seabass does not offer to do it.
    Q_PROPERTY(int analysisNotAnalyzedCount READ analysisNotAnalyzedCount NOTIFY analysisStateChanged)
    Q_PROPERTY(int analysisTracksChecked READ analysisTracksChecked NOTIFY analysisStateChanged)
    Q_PROPERTY(bool analysisKnown READ analysisKnown NOTIFY analysisStateChanged)
    Q_PROPERTY(bool analysisLibraryPresent READ analysisLibraryPresent NOTIFY analysisStateChanged)
    Q_PROPERTY(QString analysisError READ analysisError NOTIFY analysisStateChanged)
    Q_PROPERTY(int sampleRateMissingCount READ sampleRateMissingCount NOTIFY sampleRatesChanged)
    Q_PROPERTY(int sampleRateFixableCount READ sampleRateFixableCount NOTIFY sampleRatesChanged)
    Q_PROPERTY(bool sampleRateFillStaged READ sampleRateFillStaged NOTIFY sampleRatesChanged)
    // The check itself could not run. Distinct from finding nothing:
    // without it, a library that would not open showed the same green
    // "every track says what it is" as a healthy one.
    Q_PROPERTY(QString sampleRateError READ sampleRateError NOTIFY sampleRatesChanged)
    // Playlists that do not hold the same tracks in every library on the
    // stick (domain::findPlaylistDifferences), and Engine playlist entries
    // naming no track. Checked by the last leg of a full scan.
    Q_PROPERTY(bool playlistsChecked READ playlistsChecked NOTIFY playlistsChanged)
    Q_PROPERTY(QString playlistsError READ playlistsError NOTIFY playlistsChanged)
    Q_PROPERTY(int playlistDifferenceCount READ playlistDifferenceCount NOTIFY playlistsChanged)
    // Each {name, missingSomewhere, sides: [{format, library, hasPlaylist,
    // members, lacking: [titles], extra: [titles], notInEveryLibrary}],
    // references: [{format, library, adds, removes, swaps, leftOut,
    // creates: [library names the playlist is made in], createdTracks:
    // the most any of those copies gets}], staged: the
    // reference format followed, "delete", or ""}. `adds` counts the rows
    // a created copy gets too. `conflict`: "" or why Seabass cannot tell
    // which playlist this is (#411), with no sides and no references.
    // `unsureTracks`: tracks left as they are, their file cannot be told
    // from another of almost the same name (#475). `twoFiles`: those of
    // them with both files on the stick.
    Q_PROPERTY(QVariantList playlistDifferences READ playlistDifferences NOTIFY playlistsChanged)
    // The playlist whose "Delete Playlist" is being looked up on the stick
    // (deletePlaylistEverywhere, off the GUI thread), or "": the page shows
    // it busy, and no other delete starts meanwhile.
    Q_PROPERTY(QString deletingPlaylist READ deletingPlaylist NOTIFY playlistsChanged)
    Q_PROPERTY(int danglingPlaylistEntryCount READ danglingPlaylistEntryCount NOTIFY playlistsChanged)
    // Each {playlist, entries}.
    Q_PROPERTY(QVariantList danglingPlaylists READ danglingPlaylists NOTIFY playlistsChanged)
    Q_PROPERTY(bool danglingFixStaged READ danglingFixStaged NOTIFY playlistsChanged)
    // Engine playlist entries the player cannot see (infrastructure::
    // engine::unresolvedPlaylistEntries): each {playlist, entries}.
    Q_PROPERTY(int unresolvedPlaylistEntryCount READ unresolvedPlaylistEntryCount NOTIFY playlistsChanged)
    Q_PROPERTY(QVariantList unresolvedPlaylists READ unresolvedPlaylists NOTIFY playlistsChanged)
    Q_PROPERTY(bool unresolvedFixStaged READ unresolvedFixStaged NOTIFY playlistsChanged)
    // Files no library on the stick has in any playlist (domain::
    // findTracksInNoPlaylist), checked with the playlists. Each {filePath,
    // title, artist, libraries, staged}. stickHasPlaylists false means
    // every track is listed, and nothing is offered for deletion.
    Q_PROPERTY(int noPlaylistTrackCount READ noPlaylistTrackCount NOTIFY playlistsChanged)
    Q_PROPERTY(QVariantList noPlaylistTracks READ noPlaylistTracks NOTIFY playlistsChanged)
    Q_PROPERTY(bool stickHasPlaylists READ stickHasPlaylists NOTIFY playlistsChanged)
    Q_PROPERTY(int noPlaylistStagedCount READ noPlaylistStagedCount NOTIFY playlistsChanged)
    // OneLibrary rows whose cue table holds cues their analysis file does
    // not (#57), checked in the OneLibrary leg. Each {contentId, title,
    // artist, filePath, extra (what the table holds beyond the file),
    // fileCues, staged}. The repair removes the extra cues from the table.
    // Rows left alone (no analysis file read, cue kinds Seabass does not
    // understand) are counted, not listed.
    Q_PROPERTY(bool cueTablesChecked READ cueTablesChecked NOTIFY cueTablesChanged)
    Q_PROPERTY(QString cueTablesError READ cueTablesError NOTIFY cueTablesChanged)
    Q_PROPERTY(int cueTableRowCount READ cueTableRowCount NOTIFY cueTablesChanged)
    Q_PROPERTY(QVariantList cueTableRows READ cueTableRows NOTIFY cueTablesChanged)
    Q_PROPERTY(int cueTableStagedCount READ cueTableStagedCount NOTIFY cueTablesChanged)
    Q_PROPERTY(int cueTableLeftAloneCount READ cueTableLeftAloneCount NOTIFY cueTablesChanged)
    // Tracks whose analysis file the scan came across damaged or unreadable
    // as it read their cues (#363), by audio file: {title, artist,
    // filePath, audioThere}. Not every broken one: a waveform or a beat
    // grid is not read here (AnalysisFilesController reads them all).
    Q_PROPERTY(QVariantList damagedAnalysisTracks READ damagedAnalysisTracks NOTIFY damagedAnalysisChanged)
    // Track files the scan could not look at, one "<path> (<why>)" each.
    // Their rows are in no finding: whether the file is there is unknown.
    Q_PROPERTY(QStringList uncheckedFiles READ uncheckedFiles NOTIFY uncheckedFilesChanged)
    // Track files a Mac cannot tell from another by name, or cannot open
    // although they are there (#477), one "<path>: <why>" each. Their rows are
    // in no finding.
    Q_PROPERTY(QStringList namesInDoubt READ namesInDoubt NOTIFY uncheckedFilesChanged)
    // Paths a library spells with an accented letter written another way
    // than the stick does (#501), one per file. Their rows are in no finding:
    // the file may well be there, so nothing may offer to remove them.
    Q_PROPERTY(QStringList otherAccentForm READ otherAccentForm NOTIFY accentNamesChanged)
    // The same tracks once the last leg has every library, each with what
    // can be done about it: expectedPath, title, artist, libraries, file,
    // reason, fileTitle and fileArtist (its own tags), sizes, difference
    // (of the two names, in words), whyNot (nothing is offered), whatNext,
    // onlyDeviceLibrary, oneClick, oneToConfirm,
    // staysInDeviceLibrary, staged.
    Q_PROPERTY(QVariantList accentNames READ accentNames NOTIFY accentNamesChanged)
    Q_PROPERTY(QString accentNamesError READ accentNamesError NOTIFY accentNamesChanged)
    Q_PROPERTY(int accentNameOfferedCount READ accentNameOfferedCount NOTIFY accentNamesChanged)
    // Of those, the ones only DeviceLibrary spells otherwise: nothing to do.
    Q_PROPERTY(int accentNameOnlyDeviceLibraryCount READ accentNameOnlyDeviceLibraryCount NOTIFY accentNamesChanged)
    Q_PROPERTY(int unstagedAccentNameOneClickCount READ unstagedAccentNameOneClickCount NOTIFY accentNamesChanged)
    Q_PROPERTY(int accentNameStagedCount READ accentNameStagedCount NOTIFY accentNamesChanged)
    // Analysis in the wrong folder (#551): rows of {key, title, artist, path,
    // folder, rekordboxOwn, rekordbox, oneLibrary, seabassMade, ticked,
    // staged, place, ourCues, theirCues, why}. `place` is "" until the page
    // looked at the folders (lookAtAnalysisFolders), then one of free,
    // player, same, conflict, kept, cannottell, nofolder, nothing.
    Q_PROPERTY(QVariantList analysisFolders READ analysisFolders NOTIFY analysisFoldersChanged)
    Q_PROPERTY(QString analysisFolderError READ analysisFolderError NOTIFY analysisFoldersChanged)
    Q_PROPERTY(bool analysisFoldersChecked READ analysisFoldersChecked NOTIFY analysisFoldersChanged)
    Q_PROPERTY(int analysisFolderCount READ analysisFolderCount NOTIFY analysisFoldersChanged)
    Q_PROPERTY(int analysisFolderTickedCount READ analysisFolderTickedCount NOTIFY analysisFoldersChanged)
    Q_PROPERTY(int analysisFolderStagedCount READ analysisFolderStagedCount NOTIFY analysisFoldersChanged)
    Q_PROPERTY(bool analysisFoldersLooked READ analysisFoldersLooked NOTIFY analysisFoldersChanged)
    // Rows Seabass made (export.pdb's, master ids 0) that can move with no
    // choice: not a conflict, not left as they are. Known once looked.
    Q_PROPERTY(int analysisFolderSeabassMadeCount READ analysisFolderSeabassMadeCount NOTIFY analysisFoldersChanged)
    Q_PROPERTY(bool analysisFolderSeabassMadeStaged READ analysisFolderSeabassMadeStaged NOTIFY analysisFoldersChanged)
    // Rows whose path could not be read: neither there nor missing.
    Q_PROPERTY(QStringList unreadEntries READ unreadEntries NOTIFY uncheckedFilesChanged)
    // Tracks whose rows point at a file that is gone, and the files on
    // the stick that may be it (#103): "N tracks point at a file that has
    // moved. Found on the stick: M." Checked by the last leg of a full
    // scan. Each {expectedPath, title, artist, libraries, candidates:
    // [{filePath, confidence: "high"|"confirm", reason}], oneClick,
    // oneToConfirm, relinkRefusal, staged: "" | "move" | "relink"}. A
    // finding with one candidate can be repaired by moving the file back
    // (moveFileBack, the default, no catalog written) or, when
    // relinkRefusal is empty, by pointing the catalogs at the file
    // (relinkMovedFile). Several candidates, or none, is report only, and
    // so is `severalFiles` (domain::MovedFileFinding::severalFiles()).
    Q_PROPERTY(bool movedFilesChecked READ movedFilesChecked NOTIFY movedFilesChanged)
    Q_PROPERTY(QString movedFilesError READ movedFilesError NOTIFY movedFilesChanged)
    Q_PROPERTY(int movedFileCount READ movedFileCount NOTIFY movedFilesChanged)
    Q_PROPERTY(int movedFileFoundCount READ movedFileFoundCount NOTIFY movedFilesChanged)
    // Findings with exactly one high-confidence candidate: what Move All
    // Back does, and what is left for it to do.
    Q_PROPERTY(int movedFileOneClickCount READ movedFileOneClickCount NOTIFY movedFilesChanged)
    Q_PROPERTY(int unstagedMovedFileOneClickCount READ unstagedMovedFileOneClickCount NOTIFY movedFilesChanged)
    Q_PROPERTY(int movedFileStagedCount READ movedFileStagedCount NOTIFY movedFilesChanged)
    Q_PROPERTY(QVariantList movedFiles READ movedFiles NOTIFY movedFilesChanged)
    // Files an interrupted import left on the stick (a copy made ahead
    // and never taken into a library, or one stopped part way). Each
    // entry: path, name, folder, whole, bytes, staged.
    Q_PROPERTY(bool importLeftoversChecked READ importLeftoversChecked NOTIFY importLeftoversChanged)
    Q_PROPERTY(QString importLeftoversError READ importLeftoversError NOTIFY importLeftoversChanged)
    Q_PROPERTY(int importLeftoverCount READ importLeftoverCount NOTIFY importLeftoversChanged)
    Q_PROPERTY(int importLeftoverStagedCount READ importLeftoverStagedCount NOTIFY importLeftoversChanged)
    Q_PROPERTY(QVariantList importLeftovers READ importLeftovers NOTIFY importLeftoversChanged)
    // Whether an Engine player will offer to import the rekordbox library
    // over the Engine side on the next insert, and whether the fix for
    // that is staged. See infrastructure/engine/engine_import_state.hpp:
    // accepting that offer overwrites the Engine metadata this app
    // repairs, so it is worth saying before the stick is in the player.
    Q_PROPERTY(bool playerWillOfferImport READ playerWillOfferImport NOTIFY importStateChanged)
    Q_PROPERTY(bool importMarkStaged READ importMarkStaged NOTIFY importStateChanged)
    Q_PROPERTY(bool artworkRepairStaged READ artworkRepairStaged NOTIFY artworkChanged)
    // Backs the Playlist picker in JunkCuePage.qml -- same shape/
    // convention as SyncController's own playlistNames/
    // playlistTrackCounts (index 0 of ["All tracks"] + these is the "no
    // filter" choice; see PlaylistPickerCombo.qml). Unfiltered by
    // whatever playlist scan() was last given, so picking one never
    // shrinks the picker's own list of choices.
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY issuesChanged)
    // The error on show is that the playlist asked for may be any of
    // several (ambiguousPlaylistText()).
    Q_PROPERTY(bool playlistRefused READ playlistRefused NOTIFY issuesChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY issuesChanged)

public:
    explicit LibraryConsistencyController(QObject *parent = nullptr);
    // Stops a scan still running and waits for it, and waits for a
    // filesystem repair to finish: nothing started here outlives the page.
    // See the definition.
    ~LibraryConsistencyController() override;
    // Scan tasks running right now, across every controller.
    static int runningScanTasksForTesting();
    // The moved-file findings a scan of the library at these paths would
    // have listed (#103), put in place without one: a test of what the
    // page may stage needs findings no fixture produces, such as two that
    // share their one file.
    void setMovedFilesForTesting(const QString &rekordboxPath, const QString &enginePath,
                                 std::vector<MovedFileEntry> entries);
    // The node titles the last scan found in `reference` for `playlist`
    // (PlaylistFinding::titlesByReference), which Follow hands Engine to
    // build a missing folder by (#327). Empty when there are none.
    Q_INVOKABLE QStringList playlistTitlesForTesting(const QString &playlist, const QString &reference) const;
    // For tests only: drops them, as a scan that could not read them leaves the finding:
    // the case whose create is refused at staging (#324).
    Q_INVOKABLE void forgetPlaylistTitlesForTesting(const QString &playlist, const QString &reference);

    LibraryConsistencyIssueListModel *issuesModel() { return &m_model; }
    JunkCueIssueListModel *junkCuesModel() { return &m_junkCueModel; }
    // A scan leg outstanding (docs/async-requests.md). Legs chain inside
    // the previous leg's ending, so busy never dips between formats.
    bool busy() const { return m_scan.busy(); }
    bool writing() const;
    bool canUndo() const;
    int stagedCount() const { return static_cast<int>(m_stagedIssues.size() + m_stagedJunk.size()); }
    int stagedIssueCount() const { return static_cast<int>(m_stagedIssues.size()); }
    // Cues, not entries in m_stagedJunk: that map holds one entry per
    // TRACK, and the page prints this beside a sentence counting cues
    // ("I found 185 cue(s) sitting at 0:00" over "173 staged"). The
    // model knows which rows are staged, and a row is a cue.
    int stagedJunkCueCount() const { return m_junkCueModel.count() - m_junkCueModel.unstagedCount(); }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    // "rekordbox"/"engine"/"onelibrary" while that format's scan is
    // actually running, empty once the whole sequence finishes, lets
    // the page show "Scanning Engine..." progressively.
    QString scanningFormat() const { return m_scanningFormat; }
    ScanDepth scanDepth() const { return m_scanDepth; }
    QString scanPhase() const { return m_scanPhase; }
    void setScanDepth(ScanDepth depth);
    QString errorMessage() const { return m_errorMessage; }
    bool playlistRefused() const { return !m_playlistRefusal.isEmpty() && m_errorMessage == m_playlistRefusal; }
    QString statusMessage() const { return m_statusMessage; }
    QStringList playlistNames() const { return m_playlistNames; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    // Computed directly from the model rather than counted via realized
    // ListView delegates in QML. ListView virtualizes, so itemAtIndex()
    // is null for anything outside the visible/cache range, which would
    // silently undercount on a long list.
    int repairableCount() const;
    int chooseCount() const;
    int unstagedRepairableCount() const { return m_model.repairableUnstaged(); }
    int changedRepairableCount() const { return m_model.repairableChangedSinceChosen(); }
    int unstagedJunkCueCount() const { return m_junkCueModel.unstagedCount(); }
    int removeAllCueCount() const;
    int removeAllLeavesCueCount() const;

    // Cover art, Engine only. A track counts as readable when its art is
    // stored the way Engine stores its own: a hash, with the image in
    // "Engine Library/Artwork". Anything still pointing at the importing
    // computer's path is art no player will show.
    bool stickReadOnly() const { return m_stickReadOnly; }
    QString stickTrouble() const { return m_stickTrouble; }
    bool repairingFilesystem() const { return m_repairingFilesystem; }
    // What the last check said, empty until one has run.
    QString filesystemMessage() const { return m_filesystemMessage; }

    int artworkTracksWithArt() const { return m_artwork.tracksWithArt; }
    int artworkReadableCount() const { return m_artwork.readableByAPlayer; }
    int artworkUnreadableCount() const { return static_cast<int>(m_artwork.unreadable.size()); }
    int artworkRepairableCount() const { return m_artwork.repairable(); }
    int artworkPlayerOnlyCount() const { return static_cast<int>(m_artwork.playerOnly.size()); }
    int artworkNotComparedCount() const { return m_artwork.playerOnlyNotCompared; }
    int artworkPlayerOnlyToCopyCount() const { return m_artwork.playerOnlyToCopy(); }
    QString artworkPlayerOnlyLabel() const { return QString::fromStdString(m_artwork.stickLabel); }
    // The two faults are different things to say to a person, and the
    // notice said the first one about both: an imported path points at the
    // importing computer and can be repaired from the rekordbox art beside
    // it, while a missing cached file is a row that is already right with
    // its image deleted, which nothing here can put back.
    int artworkImportedCount() const;
    int artworkCoverUnknownCount() const;
    int artworkOtherCoverCount() const;
    int artworkMissingFileCount() const;
    // Art whose file is there and holds nothing a player can draw: what
    // a stick pulled mid-write leaves behind.
    int artworkEmptyFileCount() const;
    // And a third: the track asked for art, and the row it points at has
    // no hash to find it by. Nothing here can repair that.
    int artworkBrokenRowCount() const;
    // Art kept inside the database whose image is empty. Filled in, or a
    // row of its own for a track sharing the row, in the database.
    int artworkEmptyInDatabaseCount() const;
    // Covers kept inside the database in a form Seabass leaves alone: bytes
    // that are neither JPEG nor PNG. Not among the faults.
    int artworkLeftAloneCount() const { return static_cast<int>(m_artwork.leftAlone.size()); }
    // Covers kept inside the database whose value could not be read to
    // check it. Not among the faults, and not left alone for good either.
    int artworkUncheckedCount() const { return static_cast<int>(m_artwork.unchecked.size()); }
    // Set when the audit could not read the database. Without it an audit
    // that failed looks exactly like a library with nothing wrong: no
    // counts, no notice, no word to the user.
    QString artworkError() const { return QString::fromStdString(m_artwork.error); }
    QString artworkBackupProblem() const { return QString::fromStdString(m_artwork.backupProblemLeft()); }
    // Staged as one change per track (the unit the save summary counts),
    // so "staged" is "any of them is".
    bool artworkRepairStaged() const { return !m_stagedArtwork.empty(); }
    // #38. analysisKnown is false for an Engine 1.x library, which has
    // no such column, and for one that could not be read -- neither is
    // "nothing to analyse", and the page must not say so.
    int analysisNotAnalyzedCount() const { return m_analysisState.notAnalyzed; }
    int analysisTracksChecked() const { return m_analysisState.tracksChecked; }
    bool analysisKnown() const { return m_analysisState.error.empty() && m_analysisState.hasColumn; }
    bool analysisLibraryPresent() const { return m_analysisState.libraryPresent; }
    QString analysisError() const { return QString::fromStdString(m_analysisState.error); }
    int sampleRateMissingCount() const { return static_cast<int>(m_sampleRates.missing.size()); }
    int sampleRateFixableCount() const { return m_sampleRates.fixable(); }
    bool sampleRateFillStaged() const { return m_sampleRateFillStaged; }
    QString sampleRateError() const { return QString::fromStdString(m_sampleRates.error); }
    bool playlistsChecked() const { return m_playlistsChecked; }
    int noPlaylistTrackCount() const { return static_cast<int>(m_noPlaylist.tracks.size()); }
    QVariantList noPlaylistTracks() const;
    bool stickHasPlaylists() const { return m_noPlaylist.stickHasPlaylists; }
    int noPlaylistStagedCount() const { return static_cast<int>(m_stagedNoPlaylistFiles.size()); }
    bool cueTablesChecked() const { return m_cueTablesChecked; }
    QString cueTablesError() const { return m_cueTablesError; }
    int cueTableRowCount() const { return static_cast<int>(m_cueTables.excess.size()); }
    QVariantList cueTableRows() const;
    QVariantList damagedAnalysisTracks() const;
    QStringList uncheckedFiles() const;
    QStringList namesInDoubt() const;
    QStringList otherAccentForm() const;
    QVariantList accentNames() const;
    QString accentNamesError() const { return m_accentNamesError; }
    int accentNameOfferedCount() const;
    int accentNameOnlyDeviceLibraryCount() const;
    int unstagedAccentNameOneClickCount() const;
    int accentNameStagedCount() const;
    QVariantList analysisFolders() const;
    QString analysisFolderError() const { return m_analysisFolderError; }
    bool analysisFoldersChecked() const { return m_analysisFoldersChecked; }
    int analysisFolderCount() const;
    int analysisFolderTickedCount() const;
    int analysisFolderStagedCount() const;
    bool analysisFoldersLooked() const { return m_analysisFoldersLooked; }
    int analysisFolderSeabassMadeCount() const;
    bool analysisFolderSeabassMadeStaged() const;
    QStringList unreadEntries() const;
    int cueTableLeftAloneCount() const { return m_cueTables.noReadableFile + m_cueTables.notUnderstood; }
    int cueTableStagedCount() const;
    bool movedFilesChecked() const { return m_movedFilesChecked; }
    QString movedFilesError() const { return m_movedFilesError; }
    int movedFileCount() const { return static_cast<int>(m_movedFiles.size()); }
    int movedFileFoundCount() const;
    int movedFileOneClickCount() const;
    int unstagedMovedFileOneClickCount() const;
    int movedFileStagedCount() const;
    QVariantList movedFiles() const;
    bool importLeftoversChecked() const { return m_importLeftoversChecked; }
    QString importLeftoversError() const { return m_importLeftoversError; }
    int importLeftoverCount() const { return static_cast<int>(m_importLeftovers.size()); }
    int importLeftoverStagedCount() const;
    QVariantList importLeftovers() const;
    QString playlistsError() const { return m_playlistsError; }
    int playlistDifferenceCount() const { return static_cast<int>(m_playlistFindings.size()); }
    QVariantList playlistDifferences() const;
    int danglingPlaylistEntryCount() const;
    QVariantList danglingPlaylists() const;
    bool danglingFixStaged() const { return m_danglingFixStaged; }
    int unresolvedPlaylistEntryCount() const;
    QVariantList unresolvedPlaylists() const;
    bool unresolvedFixStaged() const { return m_unresolvedFixStaged; }
    bool playerWillOfferImport() const { return m_importState.playerWillOfferImport(); }
    bool importMarkStaged() const { return m_importMarkStaged; }

    // Scans every format actually present: rekordbox if rekordboxPath is
    // non-empty, engine if enginePath is non-empty, onelibrary if
    // exportLibrary.db exists under rekordboxPath. Progressive: each
    // format's issues are added to the model as soon as that format's
    // scan finishes, not all at once at the end. playlistName empty (the
    // default) scans/checks the whole library, same as before this
    // parameter existed; a real name scopes both the junk-cue list and
    // the consistency check to just that playlist's tracks, via
    // domain::TrackScope -- playlistNames/playlistTrackCounts themselves
    // stay unfiltered so the picker never shrinks its own choices.
    Q_INVOKABLE void scan(const QString &rekordboxPath, const QString &enginePath,
                           const QString &playlistName = QString());

    // Stages repairing every currently-Repairable issue across every
    // format: merged cues onto each survivor where needed, then the
    // broken rows removed. Never touches Conflict/Missing issues.
    Q_INVOKABLE void repairAll();
    // Same, scoped to the single issue at index.
    Q_INVOKABLE void repairOne(int index);
    Q_INVOKABLE void chooseCopy(int index, int copy);
    // Stages deleting a single Missing issue's broken row(s), OneLibrary
    // only (see class comment). No-op for a rekordbox/Engine issue.
    Q_INVOKABLE void deleteOrphan(int index);
    Q_INVOKABLE void unstageIssue(int index);

    // Stages giving every repairable track Engine's own artwork storage:
    // the image copied into the library, the row pointed at it. Save
    // writes it, like every other change on this page.
    // Hands the stick to the platform's own check-and-repair: udisks2
    // behind polkit on Linux, an elevated Repair-Volume behind UAC on
    // Windows, diskutil on macOS. Seabass itself never elevates.
    Q_INVOKABLE void repairStickFilesystem();
    // Re-runs the repair a lock refusal stopped, after "Remove Lock".
    Q_INVOKABLE void retryLockedAction();
    // Replaces infrastructure::media::repairFilesystem() for tests, since
    // the real one unmounts and repairs a drive. An empty function puts
    // the real one back. Not thread-safe against a repair in flight: set
    // it before the repair starts.
    static void setFilesystemRepairForTesting(
        std::function<infrastructure::media::FilesystemRepairResult(const std::string &mountPoint)> repair);

    Q_INVOKABLE void repairArtwork();
    // Stages copying the covers a Denon player resolves by path into
    // Engine's own storage, so Engine DJ on a computer shows them too.
    // Optional: nothing is broken without it. Staged and unstaged
    // together with repairArtwork()'s changes.
    Q_INVOKABLE void embedPlayerOnlyArtwork();
    // Stages writing every sample rate a file could answer for. Staging
    // only, like every other fix here: Save writes it.
    Q_INVOKABLE void fillSampleRates();
    Q_INVOKABLE void unstageSampleRateFill();
    // Stages making `playlist` hold, in every other library, what it
    // holds in `reference` ("rekordbox", "onelibrary", "engine"), within
    // what can be written (see PlaylistFinding). Staging another
    // reference for the same playlist replaces the first. A library
    // without the playlist gets it made, holding what it lists of the
    // reference's.
    Q_INVOKABLE void alignPlaylist(const QString &playlist, const QString &reference);
    // Stages deleting `playlist` from every library on the stick that has
    // it; the tracks stay. One resolution per playlist: this replaces a
    // staged alignPlaylist() of it, and that replaces this. Where it is a
    // folder or a playlist holding others is read from the stick first,
    // off the GUI thread (deletingPlaylist meanwhile); a call while one is
    // read is ignored. What is read is dropped when a scan or another
    // stick has come since (the status says so), and when the playlist
    // was matched or unstaged, or the edits discarded, meanwhile.
    Q_INVOKABLE void deletePlaylistEverywhere(const QString &playlist);
    QString deletingPlaylist() const { return m_deletingPlaylist; }
    // Takes back whichever of the two is staged for `playlist`.
    Q_INVOKABLE void unstagePlaylist(const QString &playlist);
    // Stages deleting these files (by filePath, from noPlaylistTracks) the
    // way Clean Up deletes a duplicate: out of every library, the file on
    // the pending-deletions list. Replaces what was staged before. Refused
    // on a stick with no playlists.
    Q_INVOKABLE void deleteTracksInNoPlaylist(const QStringList &filePaths);
    Q_INVOKABLE void unstageTracksInNoPlaylist();
    // Stages removing the cues only the table holds from these rows (by
    // contentId, from cueTableRows), added to what is staged: one change
    // for every staged row. Empty: every listed row.
    Q_INVOKABLE void repairCueTables(const QStringList &contentIds);
    Q_INVOKABLE void unstageCueTable(const QString &contentId);
    Q_INVOKABLE void unstageCueTables();
    // Stages moving the one candidate file of the finding for
    // `expectedPath` (from movedFiles) back to that path: repair A of
    // #103, no catalog written. Refused for a finding with several
    // candidates or none; a candidate that needs confirming is the page's
    // to confirm before it calls this.
    Q_INVOKABLE void moveFileBack(const QString &expectedPath);
    // moveFileBack() for every finding with one high-confidence candidate
    // that is not staged yet.
    Q_INVOKABLE void moveAllFilesBack();
    // Stages pointing every catalog's row for `expectedPath` at the one
    // candidate instead: repair B. Refused when the finding's
    // relinkRefusal is not empty. Replaces a staged moveFileBack() of the
    // same finding, and that replaces this.
    Q_INVOKABLE void relinkMovedFile(const QString &expectedPath);
    Q_INVOKABLE void unstageMovedFile(const QString &expectedPath);
    Q_INVOKABLE void unstageMovedFiles();
    // Stages pointing OneLibrary's and Engine's rows for `expectedPath`
    // (from accentNames) at the file as the stick stores its name. One that
    // needs confirming is the page's to confirm before it calls this. All
    // staged ones are one change (RespellAccentsChange).
    Q_INVOKABLE void putAccentRight(const QString &expectedPath);
    // For every one that needs no confirming and is not staged yet.
    Q_INVOKABLE void putAllAccentsRight();
    Q_INVOKABLE void unstageAccentName(const QString &expectedPath);
    Q_INVOKABLE void unstageAccentNames();

    // Analysis in the wrong folder (#551). `key` is a row's key from
    // analysisFolders. A tick is the staging: ticking restages the one
    // change for the ticked rows, no tick left unstages it, and nothing is
    // ticked by a scan or by opening the page. A conflict row ticked uses
    // the analysis the library names (AnalysisMoveChoice::UseNamed).
    Q_INVOKABLE void setAnalysisFolderTicked(const QString &key, bool ticked);
    // Ticks, or unticks, every row analysisFolderSeabassMadeCount counts.
    Q_INVOKABLE void setAllSeabassMadeAnalysisFolders(bool ticked);
    // The page opened: read the folders the rows would move to (in the
    // background), so a row says where its files go and which cues each
    // side holds; again after every scan while the page is open.
    Q_INVOKABLE void lookAtAnalysisFolders();
    Q_INVOKABLE void stopLookingAtAnalysisFolders();
    // Stages removing every listed import leftover not staged yet, one
    // change per file (RemoveImportLeftoverChange): backed up, so Undo
    // puts them back.
    Q_INVOKABLE void removeImportLeftovers();
    Q_INVOKABLE void unstageImportLeftovers();
    Q_INVOKABLE void removeDanglingPlaylistEntries();
    Q_INVOKABLE void unstageDanglingPlaylistEntries();
    Q_INVOKABLE void repairUnresolvedPlaylistEntries();
    Q_INVOKABLE void unstageUnresolvedPlaylistEntries();
    // Stages telling Engine the rekordbox library is already imported.
    Q_INVOKABLE void markRekordboxImported();
    Q_INVOKABLE void unstageRekordboxImportMark();
    Q_INVOKABLE void unstageArtworkRepair();

    // Stages rewriting the track's full cue list with the offending 0:00
    // memory cue (and any other memory cue also sitting at 0, if somehow
    // more than one) removed, same "pass the complete replacement set"
    // contract as CueWriter::writeHotCues() everywhere else.
    Q_INVOKABLE void removeJunkCue(int index);
    Q_INVOKABLE void removeAllJunkCues();
    Q_INVOKABLE void unstageJunkCue(int index);
    // Local-only dismiss, no write, see JunkCueIssueListModel::removeAt().
    // Unstages the row first if it was staged.
    Q_INVOKABLE void ignoreJunkCue(int index);
    Q_INVOKABLE void ignoreAllJunkCues();

    // Reverts every file the last save touched (the session's undo).
    Q_INVOKABLE void undoLastOperation();

    bool scanCancellable() const { return busy() && !writing(); }
    Q_INVOKABLE void cancelScan();

signals:
    void scanCancelled();
    void busyChanged();
    void writingChanged();
    void scanProgressChanged();
    void scanningFormatChanged();
    void scanDepthChanged();
    void scanPhaseChanged();
    void errorMessageChanged();
    void statusMessageChanged();
    void issuesChanged();
    void artworkChanged();
    void analysisStateChanged();
    void sampleRatesChanged();
    void playlistsChanged();
    void cueTablesChanged();
    void damagedAnalysisChanged();
    void uncheckedFilesChanged();
    void accentNamesChanged();
    void analysisFoldersChanged();
    void movedFilesChanged();
    void importLeftoversChanged();
    void importStateChanged();
    void stickHealthChanged();
    // The repair is over and this is how it went. A property the page
    // could poll would not do: "it worked" and "it did not" are the whole
    // point of pressing the button, and the user who pressed it is
    // already having a bad day -- the page says it in a dialog, once, and
    // needs an edge to do that on.
    void filesystemRepairFinished(bool repaired, bool declined, const QString &message);
    // Another Seabass instance has this stick locked, so the repair was
    // not started; the page shows the same lock dialog as every other
    // direct write. "Remove Lock" re-runs the repair (retryLockedAction).
    void lockRefused(const QVariantMap &holder, const QString &libraryId);
    void canUndoChanged();

private:
    void onScanFinished(LibraryConsistencyScanResult &&result);
    void onFilesystemRepairFinished();
    // restart: supersede even a leg of the same scope (see rescanAfterWrite).
    void scanNextPendingFormat(bool restart);
    void startScanChain(const QString &rekordboxPath, const QString &enginePath, const QString &playlistName,
                        bool restart);
    // The scan again, after a write, an undo or a repair changed the stick.
    void rescanAfterWrite();
    void endScanCancelled();
    void setScanProgress(int current, int total);
    void attachSession();
    bool ensureSessionForStaging();
    int repairItemCountHint(const QString &format) const;
    // False when staging was refused; errorMessage says why.
    bool stageIssue(int index);
    // The files (application::normalizedPathKey) whose rows another change
    // staged on this page rewrites or removes: a relink points them at
    // another file, a repair or an orphan's delete takes the broken row
    // out. Deleting such a file as a track in no playlist in the same save
    // would look for rows that are gone by its turn, or take them from
    // under the other change, and the save would fail.
    std::set<std::string> filesWithStagedRowChanges() const;
    // Whether the delete of tracks in no playlist staged now holds a file
    // of `fileKey`.
    bool noPlaylistDeleteHolds(const std::string &fileKey) const;
    void stageJunkCue(int index);
    // The audio files with a row for a clustered hot cue, one isJunkCue()
    // does not cover, in any library: "Remove All" leaves every row of
    // them (#447). By file, not by row: a rekordbox write goes into
    // OneLibrary too.
    std::set<std::string> filesWithClusteredCues() const;
    int indexOfIssueKey(const QString &issueKey) const;
    int chooseAsStaged(const QString &issueKey);
    // LibraryConsistencyChecker::otherLibraryRows() of the listed rows.
    std::vector<std::vector<std::size_t>> otherLibraryRows() const;
    // Of the rows `others`, those that offer `file`
    // (application::normalizedPathKey), each with that copy's index.
    std::vector<std::pair<int, int>> sameChoiceElsewhere(const std::vector<std::size_t> &others,
                                                         const std::string &file) const;
    void chooseInOtherLibrary(const std::vector<std::size_t> &others, const std::string &file);
    int indexOfJunkKey(const QString &junkKey) const;
    void setScanningFormat(const QString &format);
    void setScanPhase(const QString &phase);
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);
    // A "Staged N ... Press Save" line, which stops being true the moment
    // nothing is staged any more -- the last change landing, an unstage, or
    // a discard. Tracked apart from any other status so clearing it never
    // wipes a message about something else.
    void setStagedStatusMessage(const QString &message);
    void clearStagedStatusIfNothingStaged();
    QString pathForFormat(const QString &format) const;
    std::shared_ptr<QtProgressReporter> makeReporter();
    // Folds one format's own playlist tally (LibraryConsistencyScanResult
    // ::playlists) into the running cross-catalog
    // union, max count per name across whichever catalogs have it -- same
    // semantics as SyncController's own collectPlaylistSummary(), just
    // applied incrementally as each format's progressive scan completes
    // instead of all at once.
    void mergePlaylists(const domain::PlaylistNames &playlists);

    LibraryConsistencyIssueListModel m_model;
    JunkCueIssueListModel m_junkCueModel;
    // The scope the scan chain was started for, to know the same request
    // again when it comes.
    QString m_scanScope;
    QPointer<LibraryEditSession> m_session;
    struct StagedInfo
    {
        QString changeId;
        QString description;
        // application::normalizedPathKey of every file whose rows it changes.
        std::set<std::string> files;
        // The library it repairs, the missing files it takes out and the one
        // it keeps (none for a delete), as keys (#449).
        std::string library;
        std::set<std::string> missing;
        std::string keeps;
    };
    std::map<QString, StagedInfo> m_stagedIssues;  // issue key -> what is staged for it
    std::map<QString, QString> m_stagedJunk;    // junk key -> change id
    infrastructure::engine::ArtworkAudit m_artwork;
    bool m_stickReadOnly = false;
    QString m_stickTrouble;
    QFutureWatcher<QString> m_troubleWatcher;
    // Asks on a worker thread: sysfs and a local file.
    void readStickTrouble(const QString &stickRoot);
    bool m_repairingFilesystem = false;
    QString m_filesystemMessage;
    QFutureWatcher<infrastructure::media::FilesystemRepairResult> m_repairWatcher;
    // The edit lock the filesystem repair holds for its whole run (#250):
    // the check unmounts and repairs the whole drive, so nothing else may
    // use the stick meanwhile. Keyed by the library id, not the mount
    // path, so it survives the stick coming back under another path; its
    // cookie lives in local app data, never on the stick, so the unmount
    // is not held up by it and nothing of it stays behind on the stick.
    DirectWriteHold m_filesystemRepairHold;
    // The cover-art changes this page has staged, by change id.
    std::set<QString> m_stagedArtwork;
    infrastructure::engine::SampleRateAudit m_sampleRates;
    infrastructure::engine::AnalysisStateAudit m_analysisState;
    std::set<QString> m_stagedSampleRates;
    bool m_sampleRateFillStaged = false;
    std::vector<PlaylistFinding> m_playlistFindings;
    // Bumped whenever m_playlistFindings is cleared or replaced: a delete's
    // lookup started under another count is of findings that are gone.
    std::uint64_t m_playlistGeneration = 0;
    // deletePlaylistEverywhere's lookup: the playlist, the libraries that
    // had it when asked, and the stick and findings it was asked of.
    struct DeleteLookup
    {
        QString playlist;
        QStringList formats;
        QString rekordboxPath;
        QString enginePath;
        std::uint64_t generation = 0;
        // A later choice for the playlist, or a discard, came while it
        // read: what it read is dropped, nothing staged.
        bool cancelled = false;
    };
    DeleteLookup m_deleteLookup;
    // Cancels the delete being read for `playlist` (any playlist when
    // empty), if one is.
    void cancelPendingDelete(const QString &playlist);
    QString m_deletingPlaylist;
    QFutureWatcher<PlaylistWhereabouts> m_deleteLookupWatcher;
    // For the two reads that are not m_scan's, this one and the import
    // state: ends their wait for a save (#271) once this page or its stick
    // goes.
    application::CancellationToken m_stickReads;
    void endStickReads();
    void onDeleteLookupFinished();
    std::vector<infrastructure::engine::DanglingPlaylistEntries> m_danglingPlaylistEntries;
    std::vector<infrastructure::engine::UnresolvedPlaylistEntries> m_unresolvedPlaylistEntries;
    bool m_playlistsChecked = false;
    QString m_playlistsError;
    // Change id -> the reference format followed, or "delete" for a
    // DeletePlaylistChange; at most one of the two per playlist.
    std::map<QString, QString> m_stagedPlaylists;
    // Takes back what is staged for `playlist` (either resolution); true
    // when something was.
    bool unstagePlaylistResolution(const std::string &playlist);
    bool m_danglingFixStaged = false;
    bool m_unresolvedFixStaged = false;
    domain::NoPlaylistScan m_noPlaylist;
    std::set<std::string> m_stagedNoPlaylistFiles;
    domain::CueTableAudit m_cueTables;
    bool m_cueTablesChecked = false;
    QString m_cueTablesError;
    std::map<std::string, DamagedAnalysisTrack> m_damagedAnalysis;  // by path key
    std::map<std::string, QString> m_uncheckedFiles;                // by path key, "<path> (<why>)"
    std::map<std::string, QString> m_namesInDoubt;                  // by path, "<path>: <why>"
    std::vector<domain::Track> m_otherAccentForm;                   // the legs' rows so far (#501)
    std::vector<application::AccentRespelling> m_accentNames;
    QString m_accentNamesError;
    std::set<std::string> m_stagedAccentNames;  // path keys, all in the one staged change
    bool accentNameStaged(const application::AccentRespelling &one) const;
    // Stages the change for the listed ones among `wanted`, in place of the
    // one staged before. False when staging was refused.
    bool restageAccentNames(std::set<std::string> wanted);

    std::vector<MisplacedAnalysis> m_analysisFolders;
    QString m_analysisFolderError;
    bool m_analysisFoldersChecked = false;
    std::set<std::string> m_tickedAnalysisFolders;  // by the row's .DAT
    std::set<std::string> m_stagedAnalysisFolders;  // the same, all in the one staged change
    struct AnalysisFolderLook
    {
        QString place;
        QString ourCues;
        QString theirCues;
        QString why;
        QString differs;  // a conflict: what differs between the two analyses
    };
    std::map<std::string, AnalysisFolderLook> m_analysisFolderLooks;  // by the row's .DAT
    bool m_analysisFoldersLooked = false;
    bool m_analysisFolderLookWanted = false;
    QFutureWatcher<std::map<std::string, AnalysisFolderLook>> m_analysisFolderLookWatcher;
    void startAnalysisFolderLook();
    bool analysisFolderSeabassMade(const MisplacedAnalysis &one) const;
    QString analysisFolderChangeId() const;
    std::string analysisFolderTrackFile(const MisplacedAnalysis &one) const;
    bool restageAnalysisFolders(std::set<std::string> wanted);
    std::map<std::string, QString> m_unreadEntries;                 // by "<format>/<row id>"
    std::set<int64_t> m_stagedCueTables;  // content ids
    // Stages one LevelCueTableChange for the listed rows among `wanted`,
    // in place of the one staged before. False when staging refused.
    bool restageCueTables(std::set<int64_t> wanted);
    // Whether the page may change what is staged now; says why not.
    bool cueTableStagingAllowed();
    bool cueTableRowStaged(int64_t contentId) const;
    std::vector<MovedFileEntry> m_movedFiles;
    bool m_movedFilesChecked = false;
    QString m_movedFilesError;
    // normalizedPathKey(expected path) -> "move" or "relink", for the
    // findings whose repair is staged (one change per finding, with one
    // id for both repairs: moved_file_changes.hpp).
    std::map<std::string, QString> m_stagedMovedFiles;
    const MovedFileEntry *movedFileEntry(const QString &expectedPath) const;
    // True when the finding's change is staged in the session now.
    bool movedFileStaged(const MovedFileEntry &entry) const;
    // Stages one repair for `entry`; false when staging refused.
    bool stageMovedFile(const MovedFileEntry &entry, bool relink);
    std::vector<infrastructure::track_import::ImportLeftover> m_importLeftovers;
    std::string m_importLeftoverStickRoot;
    bool m_importLeftoversChecked = false;
    QString m_importLeftoversError;
    // normalizedPathKey(path) of the leftovers whose removal is staged.
    std::set<std::string> m_stagedImportLeftovers;
    infrastructure::engine::RekordboxImportState m_importState;
    QFutureWatcher<infrastructure::engine::RekordboxImportState> m_importStateWatcher;
    bool m_importMarkStaged = false;
    // A rekordbox repair's OneLibrary mirror can stale another listed
    // issue: re-scan once the save that applied one has finished.
    bool m_rescanAfterSave = false;
    QString m_rekordboxPath;
    QString m_enginePath;
    // strongStickIdentityAt(the stick) when the last scan read it. The
    // filesystem repair passes it as the expected id with the stick's
    // path, so a different stick mounted there since the scan is
    // refused, not repaired (#290).
    QString m_stickStrongIdAtScan;
    // The playlistName scan() was last called with -- so the automatic
    // re-scan onWriteFinished() runs after every repair/removal stays
    // scoped to whatever playlist was selected, instead of silently
    // reverting to "All tracks".
    QString m_currentPlaylistName;
    QStringList m_playlistNames;
    // Carried from leg to leg (LibraryConsistencyScanResult::scope).
    std::optional<domain::TrackScope> m_chainScope;
    QVariantMap m_playlistTrackCounts;
    domain::PlaylistNames m_playlists;  // what the two above are made of
    std::vector<QString> m_pendingScanFormats;
    // The chain's one bar: counted by its first leg, carried to the rest.
    ScanChainPlan m_chainPlan;
    QStringList m_chainFormats;
    // Carried from the rekordbox pass to the Engine pass of the same scan.
    infrastructure::engine::ArtworkSourceByTrackFile m_artSources;
    std::shared_ptr<ArtworkRescueSources> m_rescue;
    // Where this computer keeps full stick backups, for the rescue above.
    QString m_backupDirectory;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_scanningFormat;
    QString m_scanPhase;
    ScanDepth m_scanDepth = Full;
    ScanDepth m_chainDepth = Full;  // m_scanDepth when the running chain started
    QString m_errorMessage;
    QString m_playlistRefusal;
    QString m_statusMessage;
    bool m_statusIsAboutStaging = false;

    // Last, so it is destroyed first: it cancels the leg being read and
    // lets it go.
    AsyncRequest<LibraryConsistencyScanResult> m_scan{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
