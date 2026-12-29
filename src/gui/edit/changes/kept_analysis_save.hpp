// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/kept_engine_analysis.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"

namespace seabass::gui
{

class SaveContext;

// rekordbox's analysis kept on the stick (local/kept_rekordbox_analysis_file.hpp)
// as a save keeps and restores it: Analyse again keeps it before it first
// replaces it (ReanalyseTrackChange), Restore original analysis puts it
// back (RestoreAnalysisChange).

// The kept entry's file of a track on the stick at `stickRoot`, and its
// record's; empty without a key. A change that may write or remove them
// declares both in filesToBackup(), noted absent where they are not there,
// so Undo Last Save takes a new one away and puts a removed one back.
std::string keptRekordboxAnalysisFileOf(const std::string &stickRoot, const std::string &ledgerKey);
std::string keptRekordboxRecordFileOf(const std::string &stickRoot, const std::string &ledgerKey);

// Seabass moves a track's analysis files to the folder players look in
// (Library Health, a relink, #551), and the kept original goes on naming
// the place they had: it is not written then, so an undo or a save cut
// off leaves nothing of it to mend. Here `kept` is given the place the
// track's rows name (`rowDats`, those of all its rows), in memory, where
// that is certain: kept of the file at `stickPath` ("/Contents/...", as the
// track is spelled), one kept file no row names, one file named that was
// not kept, in the folder of that path and naming that track itself.
// Otherwise false, and `kept` as it was. The
// kept bytes stay as they are.
bool keptFollowsItsTrack(infrastructure::local::KeptRekordboxAnalysis &kept, const std::vector<std::string> &rowDats,
                         const std::string &stickPath, const std::string &stickRoot);

// The audio file an original was kept of, as the stick has it: `file`, the
// name the rows have for it, or, where nothing is there by that name, the
// one file whose name differs from it in the form of an accented letter
// (paths::otherAccentForms(), #501, #617).
struct KeptAudioFile
{
    std::string file;  // empty: neither is there, or it can't be told
    bool sameSize = false;  // as `bytes`, the size it was kept with
};
KeptAudioFile keptAudioFile(const std::string &file, std::uintmax_t bytes, const std::string &stickRoot);

// The save's store on the stick: every file it creates, replaces or
// removes is backed up first (or noted absent) and protected for the
// change, so a change or a save that fails puts it back as it was. After
// the save, the names Browse's playlist menu counts by
// (keptAnalysisNamesOf()) are brought up to date for each file it touched.
infrastructure::local::StickKeptRekordboxAnalysisStore &saveKeptRekordboxStore(SaveContext &ctx,
                                                                              const std::string &stickRoot);

// The stick's analysis ledger as the save found it, read once per save;
// nullptr when it cannot be believed (it cannot be read, or is damaged).
// A missing ledger is an empty one: it knows nothing, which is not the
// same as one that cannot be believed. ledgerIncomplete(): a believed
// ledger that lists only what was recorded since an earlier one was
// moved aside (incomplete-since, or none beside one moved aside): a track
// it has no entry for may hold Seabass's analysis all the same.
const infrastructure::local::AnalysisLedger *saveAnalysisLedger(SaveContext &ctx, const std::string &stickRoot);
bool ledgerIncomplete(SaveContext &ctx, const std::string &stickRoot);

// Whether `grid` (a rekordbox::pqtzGridFingerprint(), empty for none) is
// one Seabass wrote, as the stick records it: one of `own`'s seabassGrids
// (the track's own record), the grid of any entry of the analysis ledger
// (any track's, so a track moved or renamed whose entry stayed under its
// old name is still known), or one of the seabassGrids of any record on
// the stick (read once per save, and only when the first two do not know
// it). An empty grid is never Seabass's. A ledger that cannot be believed
// adds nothing; ledgerBelieved() says whether it could be.
bool isSeabassRekordboxGrid(SaveContext &ctx, const std::string &stickRoot, const std::string &grid,
                            const infrastructure::local::KeptRekordboxRecord *own);
bool ledgerBelieved(SaveContext &ctx, const std::string &stickRoot);

// What Analyse again does with rekordbox's analysis of a track before it
// writes a new one (see ReanalyseTrackChange): decided from the grid in
// the track's .DAT now (`gridNow`, its fingerprint, empty for none),
// whether that grid is Seabass's (isSeabassRekordboxGrid()), whether the
// analysis ledger could be believed, what is kept already and its record
// (nullptr where there is none or it cannot be read). A kept original is
// never replaced: the first one kept stays until Restore puts it back or
// the person removes it in Free Up Space. The audio file's size decides
// nothing here: a file of another size with a grid Seabass knows keeps
// its kept entry as it is, and Restore then refuses the file of another
// size, as it should.
enum class KeepOriginal {
    // The grid is Seabass's and nothing is kept: nothing to keep.
    Nothing,
    // Nothing kept yet, the grid is not known for Seabass's, and the
    // analysis ledger is believed (a missing one is an empty one): kept
    // now, its origin unknown where the ledger is incomplete.
    KeepNow,
    // Kept already, and the grid is the kept one, one Seabass wrote (the
    // record's, or any record's), or none: the kept original stays, and
    // the grid this writes is added to its record.
    KeptStays,
    // Kept already, and the grid is neither the kept one nor Seabass's:
    // the track's analysis was changed outside Seabass since (rekordbox
    // analysed it anew, or the DJ set its grid). Keeping it would replace
    // the kept original and writing over it would lose it, so the track is
    // left alone, and Restore leaves it alone too. Removing the kept
    // original in Free Up Space lets the next Analyse again keep this one,
    // and discards the original Seabass kept.
    //
    // Analyse again asks this of every analysis file it writes, each with
    // that file's own kept original: one ChangedOutside or CannotTell
    // decides for the track.
    ChangedOutside,
    // Seabass cannot tell whether the grid is its own: an original is kept
    // and its record is missing or cannot be read, or nothing is kept, the
    // grid is not known for Seabass's and the analysis ledger cannot be
    // believed (damaged or unreadable: not the same as missing). Keeping
    // it would call Seabass's analysis the original, and writing over it
    // unkept could lose rekordbox's: the track is left alone.
    CannotTell,
};
KeepOriginal keepOriginalDecision(const std::string &gridNow, bool gridIsSeabass, bool ledgerBelieved,
                                  const infrastructure::local::KeptRekordboxAnalysis *kept,
                                  const infrastructure::local::KeptRekordboxRecord *record);

// The fingerprint a record holds of the player's analysis Analyse again
// kept (KeptRekordboxRecord::engineKept): of the kept entry's original
// columns and overview file, and the row it is of.
std::string keptEngineOriginalFingerprint(const application::KeptEngineAnalysis &entry);

// `kept` (the cue moves a kept entry records) with `made` (those an
// Analyse again makes now) added: a cue made moves from where an earlier
// move left it continues that move (its old place stays the first one);
// any other is a move of its own.
std::vector<infrastructure::local::KeptCueMove> withCueMoves(const std::vector<infrastructure::local::KeptCueMove> &kept,
                                                             const std::vector<infrastructure::local::KeptCueMove> &made);

// The bytes free on the stick at `stickRoot` for what a save keeps there;
// nullopt when the volume cannot be asked, which is not "no room": the
// keep goes ahead, and its write fails cleanly if it really does not fit.
std::optional<std::uint64_t> stickBytesAvailable(const std::string &stickRoot);
// Test seam: what stickBytesAvailable() answers; unset, the stick's own.
void setStickBytesAvailableForTesting(
    std::function<std::optional<std::uint64_t>(const std::string &stickRoot)> measure);
// What keeping rekordbox's analysis of a track takes on the stick, at
// most: the analysis files' own sizes (the entry, deflated, is smaller),
// and a megabyte in hand for the files Analyse again writes beside it.
inline constexpr std::uint64_t KeepReserveBytes = 1024u * 1024u;

// The file names in a stick's two kept-analysis folders, listed once per
// stick (`stickId`, empty: by its root) and kept: the menu asks each time
// it opens, and a folder of thousands of entries is not listed each time.
// Safe from any thread.
struct KeptAnalysisNames
{
    std::set<std::string> rekordbox;
    std::set<std::string> engine;
    // The rekordbox entries (their file names) whose record says Analyse
    // again kept the player's analysis with them (engineKept): read from
    // the records once with the listing, a few hundred bytes each and only
    // where an Engine entry of the same name is there, so a menu can name
    // whose original it gives back without reading the stick.
    std::set<std::string> rekordboxWithEngine;
};
// `cancel` as for relistKeptAnalysisNames(), where they are not known yet.
std::shared_ptr<const KeptAnalysisNames> keptAnalysisNamesOf(const std::string &stickId,
                                                             const std::filesystem::path &stickRoot,
                                                             const application::CancellationToken *cancel = nullptr);
// The names listed afresh, kept unless a change was noted meanwhile.
// `cancel`, where given, is asked between the records read: a warm told to
// stop (the stick pulled, the app quitting) ends with the next one
// (throwIfCancelled()), not after the whole kept folder.
std::shared_ptr<const KeptAnalysisNames> relistKeptAnalysisNames(const std::string &stickId,
                                                                 const std::filesystem::path &stickRoot,
                                                                 const application::CancellationToken *cancel = nullptr);
// The stick's current names version: up by one on every forget and every
// root change, so a listing or a note started before then can tell it is
// stale (as relistKeptAnalysisNames() does for the listing).
std::uint64_t keptAnalysisVersion(const std::string &stickId);
// What a playlist's tracks and its count are kept under: its titles where
// they are known, since two playlists can have one path (#324), else the
// path.
std::string keptPlaylistKey(const std::string &path, const std::vector<std::string> &titles);
// The kept-entry file names of a playlist's tracks (`playlist`:
// keptPlaylistKey()), for
// keptCountFromCache(). A new root resets the stick's entry and the note
// is stored, as it always was; the note is dropped only when the stick's
// version moved on since `version` was captured (a forget meanwhile, the
// stick went away). Capture `version` with keptAnalysisVersion() after
// the stick's names were listed (keptAnalysisNamesOf()), so the listing's
// root reset cannot invalidate the capture.
void noteKeptAnalysisPlaylist(const std::string &stickId, const std::filesystem::path &stickRoot,
                              const std::string &playlist, std::vector<std::string> names,
                              std::uint64_t version);
// The count for the playlist from what is kept in memory, at once: 0 when
// the stick's rekordbox kept folder is known to hold nothing, else -1 when
// the stick's names or the playlist's tracks are not known yet.
// `withEngine`, when given, is set to how many of those counted have the
// player's analysis kept with rekordbox's (KeptAnalysisNames::
// rekordboxWithEngine, and the Engine entry still there).
int keptCountFromCache(const std::string &stickId, const std::string &playlist, int *withEngine = nullptr);
// What is kept of one track (`pathKey`, the ledger's key) by Analyse
// again, from what is kept in memory, at once: Unknown while the stick's
// names are not listed yet. An Engine entry alone (Beat Grids &
// Waveforms') is None here: it goes back on that page.
enum class KeptOriginal { Unknown, None, Rekordbox, RekordboxWithEngine };
KeptOriginal keptOriginalFromCache(const std::string &stickId, const std::filesystem::path &stickRoot,
                                   const std::string &pathKey);
// Each of `files` (absolute, UTF-8) in the kept folders of the stick at
// `stickRoot` as it is on the stick now, there or not: a save's store
// tells each file it touched once the save is over, and Free Up Space
// each file it removed. The names stay right without a new listing.
void noteKeptAnalysisFilesChanged(const std::filesystem::path &stickRoot, const std::set<std::string> &files);
// What the records under a stick's root said (it went away, by its root
// where its identity is not known); a read already under way is not kept.
void forgetKeptRecordsUnder(const std::filesystem::path &stickRoot);
// For a test: how many records under the root are kept in memory.
int keptRecordsCachedForTesting(const std::filesystem::path &stickRoot);
// Test seam: called with each record the name listing is about to read,
// on the listing's thread; a hook that blocks stands for a read of a stick
// that stopped answering (#198). Empty, nothing is called.
void setKeptRecordReadHookForTesting(std::function<void(const std::filesystem::path &record)> hook);
// One stick's names and playlists (it went away), or every stick's, with
// what their records said; a listing already under way is not kept.
void forgetKeptAnalysisNames(const std::string &stickId);
void forgetKeptAnalysisNames();

}  // namespace seabass::gui
