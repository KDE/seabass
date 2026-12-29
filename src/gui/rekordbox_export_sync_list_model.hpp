// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "gui/staged_plan_model.hpp"

namespace seabass::gui
{

// The rows of Sync after Rekordbox Export's page: one per row of the
// proposal (domain::EngineUpdateProposal), grouped by section in the
// page's order (docs/sync-after-rekordbox-export-plan.md, "The page"), so
// a ListView's section.property can head them. Conflicts come first: they
// are the only rows that need an answer before staging.
//
// A row of sections playlists to restoresToRekordbox is something the
// save writes when it is ticked; a conflict is a question, ticked only by
// answering it (resolveConflict); Engine's own and the refused adds are
// shown and never written.
//
// Every row also says, line by line, exactly what the save does with it
// (details), from its own payload and the rows beside it, never from a
// file: built on demand, for the row the page expands.
//
// Nothing is ticked when the list opens (#570): a tick is the person's, and
// the page stages it at once. includeSafe() ticks what the planner offers
// and takes nothing out. A row nobody has decided comes along only with what
// it adds to: a place with its new playlist or its new track.
//
// Ticks follow the planner's rules. Rows sharing a key are one item and
// are ticked together. dependsOn holds both ways: unticking a row unticks
// every row that depends on it (a playlist's create takes its members
// with it), and ticking a row ticks what it depends on (a member brings
// its playlist's create and its track's add).
//
// A row that depends on a conflict's key is held back while the conflict
// is open (#128): unticked from the start, and it cannot be ticked until
// an answer's rows stand for that key. An answer that writes something
// ticks the rows held back for it (those ticked by default); taking the
// answer back, or one that writes nothing, leaves them unticked, so a
// new playlist inside a folder the DJ left out is not made with it.
//
// Answering a conflict adds the chosen side's edits as rows of their own
// sections, under the conflict's key, ticked; answering it the other way
// replaces them. An answer whose side writes nothing adds no row; the
// conflict row then says which side was taken (resolvedSide) and the
// save records it as decided.
class RekordboxExportSyncListModel : public QAbstractListModel, public StagedPlanModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by RekordboxExportSyncController; not constructible from QML")

public:
    enum Roles {
        // The section's name (sectionName()), for section.property.
        SectionRole = Qt::UserRole + 1,
        // Its place in the page's order, 0 for conflicts.
        SectionIndexRole,
        KindRole,
        KeyRole,
        TitleRole,
        ArtistRole,
        DetailRole,
        ReasonRole,
        IsConflictRole,
        RekordboxChoiceLabelRole,
        EngineChoiceLabelRole,
        // "", "rekordbox" or "engine": conflict rows, and the rows an
        // answer added.
        ResolvedSideRole,
        IncludedRole,
        DependsOnRole,
        StagedRole,
        StagedDescriptionRole,
        // "to Engine", "back to rekordbox", "kept"; "" for an unanswered
        // conflict and a refused add.
        DirectionRole,
        // A row an answer added (its conflict is resolvedSide's).
        FromConflictRole,
        // QStringList, one line each: what happens to this track or
        // playlist (details()).
        DetailsRole,
        // Whether the row is about one track (its cover slot), and that
        // track's cover as a local file URL (toLocalFileUrl), "" for none;
        // the fallback is the other side's copy of it, where the row has
        // both (a rating, cues, a conflict).
        HasTrackRole,
        ArtworkPathRole,
        FallbackArtworkPathRole,
        // A row that carries cues, as Sync Cue Points' rows draw them: one
        // map per copy, rekordbox's first, each SyncPlanListModel::trackMap
        // with "cueText" (its cues counted, and on the copy the save
        // writes what it gains and loses), "written" (whether the save
        // writes this copy) and "proposedCues" (what it will hold then;
        // its own cues on a copy the save leaves alone). [] for a row
        // without cues. A cue row and a cue conflict have both copies; a
        // track to add has rekordbox's alone, whose cues go to Engine.
        // The waveforms are not here: the page reads one only for a row
        // someone opens (PlaybackController::waveformFor).
        CueSidesRole,
        // The row's track to play, SyncPlanListModel::trackMap of the copy
        // the row is about (Engine's for a removal, rekordbox's for an
        // add); {} for a row without one.
        PlayTrackRole,
        // A save left this row's change alone because the stick had
        // changed since it was chosen (#425), or the list was read again and
        // the row is about something else now (#651): not ticked, and neither its
        // section's checkbox nor a side for all takes it, until it is
        // ticked, or answered, on its own. Ticked through a row that needs
        // it, it still says so.
        ChangedSinceChosenRole,
        // Whether the row can be left out until rekordbox changes it
        // (setKeptOut), and whether it is.
        CanKeepOutRole,
        KeptOutRole,
    };

    // The page's order: the questions first, then what a tick writes,
    // then what is only shown.
    enum class Section {
        Conflicts,
        Playlists,
        TracksToAdd,
        TracksToRemove,
        Membership,
        MetadataToEngine,
        CuesToEngine,
        RestoresToRekordbox,
        EngineOwnKept,
        // Playlists only Engine has: shown, never written, never removed.
        EngineOnlyPlaylists,
        NotAdded,
    };

    struct Row
    {
        Section section = Section::Playlists;
        // createPlaylist, createFolder, renamePlaylist, deletePlaylist,
        // deleteFolder, myTag, addTrack, removeTrack, addMember, removeMember,
        // rating, comment, cues, conflict, kept, notAdded.
        QString kind;
        // The planner's; an answer's rows carry the conflict's key (but
        // an old item's delete under a reused: key keeps it), and its
        // dependsOn joined with the edit's.
        domain::EngineUpdateItemHeader header;
        // Rows the save can write.
        std::optional<domain::EngineUpdateEdit> edit;
        // Conflict rows.
        std::optional<domain::EngineUpdateConflict> conflict;
        // A conflict row standing for several: tracks Engine imported from
        // rekordbox that rekordbox no longer lists, one row per Engine
        // playlist that holds them (groupImportedRowConflicts()). Answered
        // as one, each answered underneath; `conflict` is empty then.
        std::vector<domain::EngineUpdateConflict> group;
        QString groupRekordboxLabel;
        QString groupEngineLabel;
        std::string groupPlaylist;
        QVariantMap playTrack;
        QString title;
        QString artist;
        QString detail;
        // The row's track, for its cover: see HasTrackRole.
        bool hasTrack = false;
        std::string artworkPath;
        std::string fallbackArtworkPath;
        bool included = false;
        // Ticked or unticked since the rows were made: the person's own
        // choice, where `included` may still be the page's default (#448).
        bool touched = false;
        // Ticked only because a ticked row needs it: unticked again with
        // the last one that does.
        bool brought = false;
        // Unticked for no reason but something else: ticked again with it,
        // and never a "no" of the person's to record.
        enum class Waits
        {
            No,
            ForTrack,  // offered so (header.untickedWithTrack)
            ForWhatWent,  // it was ticked, and something it needs was unticked
            Offered,  // the planner's tick (header.checkedByDefault), nobody's yet
        };
        Waits waits = Waits::No;
        // ChangedSinceChosenRole.
        bool changedSinceChosen = false;
        // Unticked by that mark, itself or with what it depends on, and
        // not by the person since: never a "no" of theirs to record.
        bool untickedByMark = false;
        // Left out until rekordbox changes it ("Leave Out", #570): the save
        // records it. Only this is a "no": an unticked row is offered again.
        bool keptOut = false;
        bool keptOutBefore = false;  // by an earlier save, and shown again
        QString resolvedSide;
        // Unique for the life of the model, never reused: what an answer's
        // rows name their conflict by while indexes move.
        int uid = 0;
        int fromConflictUid = -1;
        // planKeyAt(): section, kind, key and an ordinal, so the same row
        // of the same proposal has the same key after a rescan.
        QString planKey;
        bool staged = false;
        QString stagedDescription;
    };

    explicit RekordboxExportSyncListModel(QObject *parent = nullptr);

    // The one place that says what is ticked when a list opens: nothing, or
    // (tests and the rig) all the planner offers.
    static bool tickedAtOpening();
    static void setTickedAtOpening(bool ticked);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // `stickRoot`: where paths in the detail line are shown from.
    void setProposal(const domain::EngineUpdateProposal &proposal, const std::string &stickRoot);
    void clear();
    const std::vector<Row> &rows() const { return m_rows; }

    // The conflicts a conflict row answers: its own, or its group's.
    static std::vector<const domain::EngineUpdateConflict *> conflictsOf(const Row &row);

    static QString sectionName(Section section);
    static std::optional<Section> sectionFromName(const QString &name);
    // Sections playlists to restoresToRekordbox: what a tick writes.
    static bool writable(Section section);

    // With dependsOn as above. A conflict row is ticked by answering it;
    // unticking it takes the answer back. Engine's own and the refused
    // adds cannot be ticked. False when nothing changed.
    // Ticking a row marked as changed since it was chosen takes it again,
    // and its mark goes; so does the mark of what the tick brings along.
    bool setIncluded(int row, bool included);
    // Ticking leaves out the marked rows, the tracks the DJ is known to have
    // deleted (EngineUpdateReason::DeletedBefore), and those that would bring
    // one; and a playlist with nothing else in it.
    void setSectionIncluded(Section section, bool included);
    // "All the safe ones": every row the planner ticks, but not what takes
    // something out of Engine, a playlist's order, what "all" of a section
    // leaves out, and what needs one of those. Rows behind an open conflict
    // follow its answer. False when nothing changed.
    bool includeSafe();
    // How many that are ("safe"), those not ticked yet ("left"), and the rows
    // left to a tick of their own: "removals" and "orders".
    QVariantMap safeCounts() const;
    // Every row as the list opened: no tick, no answer, nothing left out
    // since. False when nothing was chosen.
    bool selectNone();
    // Leaves the row's item out until rekordbox changes it, or offers it
    // again. Leaving out unticks it and what needs it; a tick, by hand or for
    // a row that needs it, takes it back in. False where nothing changed or
    // it cannot be: a question, an answer's row, the delete of a playlist
    // whose id rekordbox gave to another (the record cannot hold that one),
    // and cues moved with a beat grid (left alone, that is a question).
    bool setKeptOut(int row, bool keptOut);
    static bool canKeepOut(const Row &row);
    // The rows an earlier save left out, shown again: `items` are theirs
    // (EngineUpdateProposal::keptOut).
    void showKeptOut(const std::set<std::string> &items);
    // What a row was about when it was chosen: what rekordbox and Engine
    // held, and what the save would have written. Cues apart from the rest:
    // times within a millisecond are one time, and their colour is no part
    // of it.
    struct Seen
    {
        std::string words;
        std::vector<std::vector<domain::CuePoint>> cues;
        // What may have become fewer without being something else, sorted:
        // the tracks of the genre question, the playlists a track to remove
        // is in. A save that was cancelled has done some of them.
        std::vector<std::string> several;
        // Whether a choice made for `before` counts for this too.
        bool agreedIn(const Seen &before) const;
    };
    struct Choice
    {
        bool yes = false;  // ticked; of a question: rekordbox's side
        Seen seen;
        QStringList markKeys;  // markKeysAt()'s, of the row as it was
    };
    // What the person chose, by key, to choose it again in the same list
    // made anew. A question's answer is held for every conflict it answers.
    struct Choices
    {
        std::map<std::string, Choice> ticks;
        std::map<std::string, Choice> answers;
        // The rows of an answer unticked by hand: one track's genre out of a
        // question about many. While a question about several tracks is asked
        // again they are kept, and left out of its next answer.
        std::map<std::string, Seen> outOfAnswers;
        std::map<std::string, Choice> keptOut;
        std::map<std::string, Choice> waiting;  // to come with what they need
        std::map<std::string, Choice> brought;  // ticked only for a row that needs them
    };
    Choices choices() const;
    // Chooses that again, but only where the row is still about the same
    // (#651). Any other is left as the list opened, marked as changed since
    // it was chosen, and so is one whose tick or answer would bring such a
    // row along: an old answer never goes to something nobody has seen.
    void choose(const Choices &choices);
    // The row's item (its key), or a question, as it is now.
    Choice choiceOf(const std::string &key, bool yes) const;
    static Choice choiceOf(const domain::EngineUpdateConflict &conflict, bool rekordboxSide);
    // False for a row that is not a conflict, or a side nothing can be
    // written for while the other side can (a refusal: both empty).
    bool resolveConflict(int row, bool rekordboxSide);
    bool clearResolution(int row);
    // Every conflict row, answered ones included, answered the one way (a
    // refusal, which nothing answers, and one marked as changed since it
    // was chosen stay as they are), or every answer taken back; onlyOpen
    // leaves the answered ones as they are, and open those whose answer
    // makes, renames or deletes a playlist or changes what is in one: "keep
    // Engine's for the rest" leaves Engine's playlists alone (#570). One
    // model reset, not a row change per answer.
    void resolveAllConflicts(bool rekordboxSide, bool onlyOpen = false);
    void clearAllResolutions();

    // What the save does with row `row`, one line each: for a track to add
    // its tags, cues, cover and the playlists it joins in this save; for a
    // removal Engine's row and the playlists it leaves; for a membership
    // the playlist, the place and the track it goes after; for cues each
    // cue that changes, old and new; for a rating or a comment old and
    // new; for a restore what goes back and why; for a conflict what each
    // side's edits would write; for Engine's own and a refused add the
    // reason in full.
    QStringList details(int row) const;

    // Every row's section name, in row order: what the page folds by, so
    // a fold follows the rows themselves, never counts and an assumed
    // order.
    Q_INVOKABLE QStringList rowSections() const;
    // Rows per section name, every section present (0 when empty).
    QVariantMap sectionCounts() const;
    // Ticked rows per section name, every section present: what a
    // section-wide checkbox shows (ticked when every row is).
    QVariantMap sectionCheckedCounts() const;
    // Unticked rows per section name that ticking the section leaves out,
    // every section present.
    QVariantMap sectionLeftOutCounts() const;
    // What the proposal holds, for the page's overview bar, rows per
    // category, every category present: "newTracks" (tracks to add),
    // "newPlaylists" (playlist and folder creates), "changed" (membership
    // adds, ratings and comments, cues to Engine, everything going back
    // onto rekordbox), "removed" (tracks to remove, playlist and folder
    // deletes, membership removes), "other" (renames). Conflicts, Engine's
    // own and the refused adds are not in it.
    QVariantMap categoryCounts() const;
    // What the proposal does, counted plainly for the overview bar's
    // legend: "tracksAdded", "tracksRemoved", "tracksMoved" (distinct
    // tracks with a membership add or remove: a track put into two
    // playlists counts once), "membershipRemoves", "playlistsCreated",
    // "playlistsRemoved", "playlistsRenamed" (folders included),
    // "ratingsAndComments", "cueTracks", "backOntoRekordbox". Conflicts,
    // Engine's own, the playlists only Engine has and the refused adds
    // are not in it; an answer's rows are.
    QVariantMap summaryCounts() const;
    // Each of categoryCounts' categories said with those counts, for the
    // legend beside its swatch: "newTracks" ("3 tracks added"),
    // "newPlaylists", "changed" ("4 tracks moved between playlists, 1
    // rating or comment changed, 2 restores onto rekordbox"), "removed" ("2 tracks removed, 1
    // playlist removed"), "other" ("2 playlists renamed"). A clause with
    // nothing in it is left out; a category with nothing is "".
    static QVariantMap legendTexts(const QVariantMap &counts);
    // Writable rows ticked.
    int checkedCount() const;
    // Conflicts not answered yet.
    int unresolvedConflictCount() const;
    // Those resolveAllConflicts(false, true) answers.
    int openAnswerCount() const;
    // Rows whose write puts Engine's cue over a 0:00 cue on rekordbox
    // (CueEdit::startCueOverEngine, "Ignore cues at 0:00" on): one per
    // track, all in the cues-back-onto-rekordbox section. The page's
    // inline note counts them; 0 with the preference off. The count is
    // what the plan does, not what will be saved: an unticked row still
    // counts, and a track that needs a decision is left out (its row
    // carries neither the flag nor such a reason).
    int startCueOverEngineCount() const;
    int rowIndexOfUid(int uid) const;
    // Rows looked at for ticks since the model was made: what a test counts,
    // so that a tick's cost follows its own rows and not the page's.
    long long rowsVisitedForTests() const { return m_rowsVisited; }

    int planCount() const override { return static_cast<int>(m_rows.size()); }
    QString planKeyAt(int index) const override;
    void setStaged(int index, bool staged, const QString &description) override;
    // These rows staged, each with what its change says, and no other.
    void setStagedRows(const std::vector<std::pair<std::size_t, QString>> &staged);
    void removePlanAt(int index) override;
    void clearStaged() override;
    // The item's key and, for cues, the track they are on: cues are listed
    // by the first that differs, which is another once the stick changed.
    QStringList markKeysAt(int index) const override;
    bool changedSinceChosen(int index) const override;

protected:
    void applyChangedMarks() override;

signals:
    void countsChanged();

private:
    Row makeRow(Section section, QString kind, const domain::EngineUpdateItemHeader &header);
    Row rowForEdit(const domain::EngineUpdateEdit &edit) const;
    void appendEdit(const domain::EngineUpdateEdit &edit);
    // The row for groups[i] == playlist (importedRowGroups() in the .cpp);
    // `gone`: rekordbox no longer has the playlist.
    void appendImportedRowGroup(const domain::EngineUpdateProposal &proposal, const std::vector<std::string> &groups,
                                const std::string &playlist, bool gone);
    // The conflict rows resolveAllConflicts() answers, by uid.
    std::vector<int> answeredByAll(bool rekordboxSide, bool onlyOpen) const;
    // The rows one answer adds for `conflict`, numbered and inserted at
    // the end of their sections; their uids go to `added`.
    void insertAnswerRows(const domain::EngineUpdateConflict &conflict, int conflictUid, bool rekordboxSide,
                          std::vector<int> &added);
    void assignPlanKey(Row &row);
    int endOfSection(Section section) const;
    void removeAnswerRows(int conflictUid);
    void announceIncluded();
    // The keys of conflicts no ticked row answers yet (#128).
    std::set<std::string> openConflictKeys() const;
    // Ticks or unticks the rows of `keys` and, by dependsOn, what goes
    // with them (setIncluded's rule). Refuses a tick (false, nothing
    // changed) that would bring a row depending on an open conflict.
    // `byHand` false: a mark unticks them, not the person.
    bool setKeysIncluded(std::vector<std::string> keys, bool included, bool byHand = true);
    // The rows that wait for one of `keys`, ticked or answered just now:
    // ticked with it, and with what else they need if that waits too. A place in a
    // playlist ticked by hand brings its track, but not the track's other
    // places: those stay offered.
    void tickWhatWaitsFor(const std::vector<std::string> &keys);
    static bool comesBack(const Row &row);
    // What a row waits for when the list opens.
    static Row::Waits waitsAtOpening(const Row &row);
    // Why a row is not one of "the safe ones", for every kind of row.
    enum class OwnTick
    {
        No,
        TakesOut,
        Order,
    };
    OwnTick needsOwnTick(const Row &row) const;
    // Whether a row nobody decided comes with `key`, ticked just now.
    bool comesAlongWith(const Row &row, const std::string &key) const;

    // The writable rows by their key and by what they need, as indexes into
    // m_rows. Made when a tick asks, dropped when rows come or go.
    struct Links
    {
        std::unordered_map<std::string_view, std::vector<std::size_t>> byKey;
        // dependsOn and dependsOnOneOf; not a row that needs its own key.
        std::unordered_map<std::string_view, std::vector<std::size_t>> neededBy;
        // Of every conflict, answered or not.
        std::set<std::string> conflictKeys;
    };
    const Links &links() const;
    const std::vector<std::size_t> &rowsOf(const std::string &key) const;
    const std::vector<std::size_t> &rowsNeeding(const std::string &key) const;
    const Row &visited(std::size_t at) const;
    bool anyIncluded(const std::vector<std::string> &keys) const;
    // An answer's new rows ticked, as setIncluded would one by one.
    void includeAnswerRows(const std::vector<int> &uids);
    static QStringList markKeysOf(const Row &row);
    static void addMarkKeys(QStringList &keys, const domain::EngineUpdateConflict &conflict);
    // The rows of answers with this key, as they are now.
    Seen seenInAnswers(const std::string &key) const;
    // Unticks what was unticked in an earlier answer (Choices::outOfAnswers),
    // among an answer's new rows.
    void leaveOutOfAnswer(const std::vector<int> &uids);
    // Whether what needs `needs` would bring along a marked row that is not
    // ticked.
    bool bringsMarked(std::vector<std::string> needs) const;
    // Which rows show the mark, no tick touched: a marked row may be
    // ticked, through one that needs it.
    void showChangedMarks();
    // The keys no "all" button may tick: the unticked marked rows', those
    // of the rows left out and, by dependsOn, those of the rows a tick of which would bring one.
    // `deletedToo`: also the unticked tracks known to be deleted, what would
    // bring one, and the playlists only they are in. `safeOnly`: also what
    // needs a tick of its own, and what waits on an open conflict.
    std::set<std::string> keysLeftOut(bool deletedToo, bool safeOnly = false) const;
    // The conflict row an answered conflict's rows wait on: the answer
    // writes something, none of its rows is ticked, and what it depends on
    // leads to a conflict still open (#128). Null when it waits on none.
    const Row *answerWaitsOn(const Row &row) const;
    QStringList detailsOf(const Row &row) const;
    QStringList editLines(const domain::EngineUpdateEdit &edit) const;
    QVariantList cueSidesOf(const Row &row) const;
    QString titleByPathKey(const std::string &pathKey) const;

    // Choices::outOfAnswers not yet used: their question is open.
    std::map<std::string, Seen> m_outOfAnswers;
    std::vector<Row> m_rows;
    mutable std::optional<Links> m_links;
    mutable long long m_rowsVisited = 0;
    // Set while resolveAllConflicts or clearAllResolutions runs inside one
    // model reset: no row signals, no announcement until the end.
    bool m_bulk = false;
    std::string m_stickRoot;
    int m_nextUid = 1;
    // Rows so far per planKey prefix, for the ordinal that ends a key.
    std::map<QString, int> m_ordinals;
};

}  // namespace seabass::gui
