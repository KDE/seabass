// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/beat_grid.hpp"
#include "domain/imported_track.hpp"
#include "domain/track.hpp"
#include "domain/waveform_from_audio.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/rekordbox/anlz_builder.hpp"
#include "infrastructure/track_import/copy_ahead.hpp"
#include "infrastructure/undo_fingerprint.hpp"

namespace seabass::gui
{

// Whether `titles` (none empty; a title may hold a "/") spell `path`.
bool importTitlesSpell(const std::vector<std::string> &titles, const std::string &path);

// The track import: one audio file from the computer put onto the stick
// and given a row in every library the stick has. In order, inside one
// save step:
//   1. the file is copied to its place under the stick's root and
//      verified (infrastructure::track_import::copyFileVerified: never
//      over a file that is there, never from a file that changed while
//      it was read);
//   2. DeviceLibrary: a track row in export.pdb with the lookup rows it
//      needs (PdbRowWriter::addTrack);
//   3. OneLibrary: a content row in exportLibrary.db
//      (OneLibraryCueWriter::addTrack);
//   4. Engine: a Track row in m.db (createEngineTrack), with the
//      analysis of setAnalysis() when there is one, else left for the
//      player to analyse.
// All three rows are filled from the one domain::ImportedTrack, so the
// libraries say the same about the track.
//
// `libraries` has to name exactly the libraries the stick has: apply()
// refuses otherwise, before it writes (an import that reaches only some
// of a stick's libraries leaves them disagreeing, which is the state the
// app exists to prevent).
//
// A failed change takes the whole save back (runSaveLoop), every track
// imported before it included. So everything that can be asked before
// the copy is: what each library's writer would refuse the row for, the
// libraries on the stick, the source file. The copy itself is not
// cancellable for the same reason; a cancel waits for the file in hand.
// What is left to fail after the copy is the stick itself.
//
// The copied audio file is declared as a file this change creates, so a
// failed save and Undo Last Save both take it away with the rows. The
// folders the copy made stay, empty.
//
// A file that is on this stick already is not copied (takeInPlace(),
// #494): step 1 falls away, the file is not declared, and no save, failed
// save or Undo touches it.
//
// The cover from the file's own tags goes with the rows (setCover).
//
// Not this change's: playlists (AddToPlaylistChange and
// EngineMembershipChange find the new rows by their file, staged after
// this one and tied to it by unitKeys()).
// A rehearsal of a batch of imports against the stick's export.pdb as it
// is now: each track's row is added to a copy of the file in memory that
// is never written, so what only the library can refuse a row for, and
// only once the rows before it are in (the last page filling up where no
// new page can be started, a lookup table that cannot take another
// name), is known when the batch is staged. A failed change takes the
// whole save back, so the one track that cannot go in must not be staged
// with the forty that can.
//
// Reads the file once, at construction; writes nothing, ever. A stick
// without export.pdb rehearses nothing and refuses nothing. The other
// two libraries have no state of this kind: what they refuse a row for
// beyond its own contents is the library as a whole (a schema, a missing
// row), which the first change of a save meets with nothing yet to lose.
class ImportRehearsal
{
public:
    // pioneerRoot: empty, or a folder without rekordbox/export.pdb, for a
    // stick without DeviceLibrary. Throws when the file is there and
    // cannot be read as one.
    explicit ImportRehearsal(const QString &pioneerRoot);
    ~ImportRehearsal();
    ImportRehearsal(const ImportRehearsal &) = delete;
    ImportRehearsal &operator=(const ImportRehearsal &) = delete;

    // The playlist the batch goes into, by its path: from here on add()
    // also rehearses the track's entry in it, as the AddToPlaylistChange
    // staged behind each import writes one. With `create`, a playlist
    // export.pdb does not have is made in the copy first, at the top
    // level, as CreatePlaylistChange makes it. Empty when the copy has
    // the playlist now; otherwise why not.
    // With `titles` that spell `path` (a title may hold a "/"), the
    // playlist is found by them and made inside its folders, each one the
    // copy lacks made first, as CreatePlaylistChange::makeFoldersFrom()
    // makes them.
    std::string usePlaylist(const std::string &path, bool create, const std::vector<std::string> &titles = {});

    // Adds `track`'s row to the rehearsal copy, and its playlist entry
    // when a playlist is in use. Empty when they went in; otherwise why
    // not. A row whose entry could not follow it stays in the copy: the
    // table that refused it refuses every later one as well.
    // `withCover`: the track's import makes an artwork row as well
    // (ImportTrackChange::setCover).
    // `withAnalysisFile`: its row will name an analysis file
    // (ImportTrackChange::setAnalysis), which makes the row longer.
    std::string add(const domain::ImportedTrack &track, std::uint64_t fileSizeBytes, bool withCover = false,
                    bool withAnalysisFile = false);

    // The playlist entry of a track export.pdb already has, by its file
    // (absolute, under the stick `pioneerRoot` is on), as an
    // AddToPlaylistChange for it writes one. Empty when it went in, or
    // was there; otherwise why not.
    std::string enter(const QString &pioneerRoot, const std::string &file);

    // The row the last add() that went in made; none without export.pdb,
    // or before one went in.
    std::optional<std::uint32_t> lastAdded() const;
    // The entry of a row add() made (lastAdded()), in the playlist in use,
    // as the AddToPlaylistChange staged for it writes one. Empty when it
    // went in, or there is no export.pdb; otherwise why not.
    std::string enterRow(std::optional<std::uint32_t> row);

    // Moves the entries add() and enter() made to `toIndex` in the playlist, in their
    // order, as PlaceInPlaylistChange does once for the batch. Empty when
    // the copy took it (or there is nothing to move); otherwise why not.
    std::string place(int toIndex);

    // The rows whose entries add() and enter() made, in order.
    std::vector<std::uint32_t> enteredForTesting() const;

private:
    struct Rows;
    std::unique_ptr<Rows> m_rows;
};

// A track's cover as JPEGs in the sizes the libraries keep: rekordbox's
// two squares of 80 and 240 pixels, and a larger one for Engine.
struct CoverPictures
{
    std::string small;
    std::string medium;
    std::string large;
};

// Reads the picture in an audio file's tags and scales it; nullopt when
// there is none or it is no picture. Given from outside: scaling a
// picture takes Qt Gui, which this library does not link
// (gui/track_import_cover.hpp has the one the app uses).
using CoverReader = std::function<std::optional<CoverPictures>(const std::string &audioFile)>;

// What Seabass's own analysis made of an audio file: the grid is
// domain::SeabassGridAnalyser's, the waveform
// domain::measureWaveform'.
struct ImportAnalysis
{
    // Every beat, on the decoder's timeline, which is Engine's
    // (infrastructure/audio/playback_timeline.hpp). Empty: no grid.
    std::vector<domain::Beat> beats;
    domain::Waveform waveform;
    // The tempo of the grid, the median of its beat spacings; 0 without
    // one. Not rounded.
    double bpm = 0.0;
    // As the analyser gives it, 0 to 1.
    double confidence = 0.0;
    // The grid follows a tempo that moves (musicanalyze::GridShape::FollowTempo):
    // one to look at before it is trusted.
    bool followsTempo = false;
    // The key the analyser heard, as rekordbox spells it ("F#m"); empty
    // where it heard none. Goes into the rows of a file whose tags name
    // no key: a tag is somebody's choice, the analysis is right on about
    // two tracks in three.
    std::string key;
    // How far that key scored above the next (KeyAnalysis::margin),
    // larger is surer; 0 without a key. Stored in the ledger only.
    double keyMargin = 0.0;
    // The audio file was damaged and the analysis is of its readable part
    // (damaged_audio.hpp: the rule, the words): said to the person beside
    // the track, never a reason to leave the analysis out. Beside the
    // analyser's result and not in it: it is the decode's, and moves no
    // revision. None: nothing to say, or the decoder cannot tell (Qt
    // Multimedia's).
    std::optional<DamagedAudio> damagedAudio;

    // What made the analysis, and of which file, for the stick's analysis
    // ledger (infrastructure/local/analysis_ledger_file.hpp).
    struct Provenance
    {
        // infrastructure::audio::AnalysisInputRevision.
        int inputRevision = 0;
        // The result's musicanalyze::Revisions.
        int gridRevision = 0;
        int keyRevision = 0;
        int waveformRevision = 0;
        // musicanalyze::version().
        std::string libraryVersion;
        // The tempo range the analysis ran with (the grid result's
        // tempoRange: the one asked for, made valid), as
        // formatTempoBpm() writes it.
        std::string tempoMin;
        std::string tempoMax;
        // The file analysed, the same before and after it was decoded.
        std::uint64_t fileSize = 0;
        std::int64_t fileMtimeUnix = 0;
        // How sure the analyser was, as the ledger writes it: the grid's
        // confidence (formatGridConfidence()) and whether it follows the
        // tempo ("0", "1"), both empty without a grid; the key's margin
        // (formatKeyMargin()), empty without a key. Stored only.
        std::string gridConfidence;
        std::string gridFollowsTempo;
        std::string keyMargin;
        // What was said of the audio, as the ledger writes it
        // (damagedAudioLedgerField()): "?" where the decoder could not
        // tell, "-" where there was nothing to say.
        std::string damagedAudio = "?";
        // The two choices in Preferences the analysis ran with, as the
        // ledger writes them (formatAnalyserSettings()).
        std::string analyserSettings = "?";
    };
    // Set by analyseForImport() for a file decoded whole that did not
    // change while it was read. An analysis without it is written to the
    // libraries all the same and gets no ledger entry: a record that
    // cannot say what made it would be believed for the wrong revisions.
    std::optional<Provenance> provenance;
};

// Decodes and analyses a file; null when it cannot be decoded, and then
// `whyNot` (where given) says why, as NotAnalysedWhy words it; an
// analyser that cannot tell leaves it empty. Given from outside: decoding
// takes Qt Multimedia, which this library does not link
// (gui/track_import_analysis.hpp has the one the app uses). Throws
// application::OperationCancelled on a cancel.
using ImportAnalyser = std::function<std::shared_ptr<const ImportAnalysis>(
    const std::string &audioFile, const application::CancellationToken &cancel, std::string *whyNot)>;

// Why a file goes onto the stick without a beat grid from Seabass's
// analysis, in a DJ's words: what the import's result says beside the
// file's name.
struct NotAnalysedWhy
{
    // The decoder could not be opened on the file, or gave no sample rate.
    static constexpr const char *AudioNotRead = "the audio could not be read";
    // The decoder stopped giving audio and did not take it up again.
    static constexpr const char *Stalled = "the audio stopped coming while it was read";
    // The decode ended on an error that is not the audio's own damage: a
    // read that failed, a decoder that gave up for another reason.
    static constexpr const char *ReadNotFinished = "the audio could not be read to its end";
    // The decoder gave up on the audio's damage before enough clean audio
    // for an analysis.
    static constexpr const char *DamagedFromStart = "the file is damaged from its first seconds";
    // The decoder opened and gave no sample, without an error.
    static constexpr const char *NoAudio = "the file holds no audio";
    // The decode went on past the longest a file may be.
    static constexpr const char *Endless = "the file is broken: it reads as more than a day of audio";
    // This build has no decoder.
    static constexpr const char *NoDecoder = "this build of Seabass cannot read audio";
    // The analysis was made and found no grid.
    static constexpr const char *NoBeat = "no beat could be found";
    // The analysis says of no file (ImportAnalysis::provenance): the file
    // was another size or time after its last sample than before its
    // first. The save would leave such an analysis out.
    static constexpr const char *FileChanged = "the file changed while it was read";
    // The analyser gave nothing and did not say why.
    static constexpr const char *NotAnalysed = "the audio could not be analysed, for a reason Seabass does not know";

    // Whether reading the file again may give an analysis this time: for
    // a decode that stalled, failed to open or to read on, a file that
    // changed while it was read, and a reason nobody knows, which is no
    // sign that a second try cannot help. Not where the file itself is
    // the reason.
    static bool againMayHelp(std::string_view why)
    {
        return why == Stalled || why == AudioNotRead || why == ReadNotFinished || why == FileChanged
               || why == NotAnalysed;
    }
    // Why reading the file again cannot help, said beside the reason;
    // empty where it may help.
    static std::string againCannotHelp(std::string_view why)
    {
        const std::string_view because = why == NoBeat ? "the whole file was read and no beat was found in it"
                                          : why == NoAudio ? "there is no audio in the file"
                                          : why == Endless ? "the file itself is broken"
                                          : why == NoDecoder ? "this build of Seabass has no audio decoder"
                                          : why == DamagedFromStart ? "the damage is in the file itself"
                                                                    : std::string_view();
        return because.empty() ? std::string() : "analysing again cannot help: " + std::string(because);
    }
};

// An analysis as rekordbox's three analysis files of a track, as the
// import writes them and Analyse again merges them into a track's own:
// the grid moved onto rekordbox's timeline (an MP3's lead-in, read from
// `audioFile`) and cut to the track, the waveform moved with it by whole
// entries, the track's length kept.
struct RekordboxAnalysisFiles
{
    // None when the analysis has no waveform, or the builder refused it
    // (`error` says why).
    std::optional<infrastructure::rekordbox::NewAnlzFiles> files;
    std::string error;
    // The grid on rekordbox's timeline; empty without one, and for an MP3
    // whose lead-in cannot be read, which has no known place on it.
    std::vector<domain::Beat> beats;
    // The file's own sample count where its container says it exactly.
    std::optional<std::uint64_t> sampleCount;
    bool isMp3 = false;
};
// `stickPath`: the file's place on the stick, as PPTH spells it;
// `durationSeconds`: its length where the waveform does not say.
RekordboxAnalysisFiles rekordboxAnalysisFilesFor(const ImportAnalysis &analysis, const std::string &audioFile,
                                                 const std::string &stickPath, double durationSeconds);

struct StickSourceMoment;

// What the libraries of another stick name (StickTrackSource::listed), for
// anlzOwner(): application::normalizedPathKey() of every place
// ("/Contents/...") a row names a file at, and of every analysis file
// ("/PIONEER/USBANLZ/.../ANLZ0000.DAT") with the number of tracks whose
// rows name it.
struct ListedPlaces
{
    std::set<std::string> places;
    std::map<std::string, int> analysisFiles;
};

// A track that comes from another stick rather than from the computer
// (#347, Export Playlist to Another Stick): what that stick has of it
// besides the audio file, which ImportTrackChange then carries over in
// place of an analysis of its own. Read from the other stick only, never
// written there.
struct StickTrackSource
{
    // The other stick's PIONEER folder; empty where it has no rekordbox
    // library.
    std::string pioneerRoot;
    // The analysis file its rekordbox rows name
    // ("/PIONEER/USBANLZ/.../ANLZ0000.DAT"); empty where they name none.
    // Every section of its .DAT, .EXT and .2EX is copied but the place:
    // the grid, the waveforms and rekordbox's cues are in them, and their
    // PPTH names the file's place on the stick, which the copy keeps;
    // where it names the place the file had before
    // (AnlzOwner::FormerPlace, #509), the copy names the place it has now.
    std::string analysisFile;
    // The other stick's Engine Library folder and the track's row there;
    // empty and -1 where it has none. The row's analysis (grid, overview,
    // waveform columns) goes into the new Engine row as kept.
    std::string engineLibraryDir;
    std::int64_t engineTrackId = -1;
    // The cues the new Engine row gets, on rekordbox's timeline: those
    // of the other stick's Engine row where it has one (loops included),
    // else those of its rekordbox rows (playlist_export_rules::cuesToTake()).
    std::vector<domain::CuePoint> cues;
    // The library they come from: "engine", "rekordbox", "onelibrary", or
    // empty for no cues (playlist_export_rules::cuesTakenFrom()).
    std::string cuesFrom;
    // Its Engine row has cues the above are not, as they were read at a
    // guessed sample rate: hot cues and loops only that row has stay
    // behind (playlist_export_rules::engineCuesStayBehind(), #433).
    bool engineCuesStayBehind = false;
    // The fields the other stick's libraries hold, over what the file's
    // tags say (its rows may have been edited since it was tagged).
    // Empty text and a tempo of 0: not known there, the tag's stays.
    std::string title;
    std::string artist;
    std::string album;
    std::string comment;
    std::string key;
    double bpm = 0.0;
    // The other stick's cover picture file; empty for none.
    std::string artworkFile;
    // What the save compares the above with (StickSourceMoment); without
    // it the save takes the above as it is.
    std::shared_ptr<const StickSourceMoment> moment;
    // analysisFilesStamp() of the analysis files, taken before the above
    // was read.
    std::string analysisStamp;
    // What the other stick's libraries name, read with the above: what
    // tells analysis files naming the place the file had before it was
    // found moved from another file's (anlzOwner(), #509). Null where not
    // read: such analysis files are then refused.
    std::shared_ptr<const ListedPlaces> listed;

    // The other stick's root, the folder above pioneerRoot.
    std::string stickRoot() const;

    // `track` with the fields above put over its own.
    domain::ImportedTrack fieldsOver(domain::ImportedTrack track) const;
};

// The other stick as an export read it, shared by all tracks of the export
// (#371). The save reads a track's analysis files and Engine analysis there
// itself, so its cues and fields have to be of that same moment: the save
// compares, and where something changed takes them from a second read.
//
// One moment is per track, not per export: a second read made halfway
// through a save, for a track whose analysis files changed, serves that
// track and those after it. The tracks written before it keep the first
// read, each still whole in itself.
//
// Between that comparison and the save's last read Seabass writes nothing
// there: a save and a direct write (Check and Repair, a copy of a library)
// are refused by EditSessionRegistry::holdLibraryReads(), held by
// LibraryEditSession::save() for the whole of this one, and a restore by
// holdSaveReadingFrom().
struct StickSourceMoment
{
    // Every database there, by path, taken before the first read. Whole
    // contents where a page is not enough (a WAL database, OneLibrary's).
    std::map<std::string, infrastructure::UndoFingerprint> databases;
    // Whether one of them is not as it was, or cannot be read to tell.
    bool changed() const;
    // analysisFilesStamp() of the playlist's analysis files, by the name
    // the libraries give them, taken before the first read too.
    std::map<std::string, std::string> analysisFiles;
    // The tracks there now, by application::normalizedPathKey() of their
    // file, each with that file's path (two files can share a key, #432);
    // or why the stick's libraries cannot be read. Never cached.
    struct Tracks
    {
        std::map<std::string, std::vector<std::pair<std::string, StickTrackSource>>> byFile;
        std::string error;
    };
    std::function<Tracks(const application::CancellationToken &)> readAgain;
    // Which stick it was: another one in its place is not read
    // (stickSourceReplaced(); LibraryEditSession::saveRefusal() asks as Save
    // is pressed, the save itself before each read of the libraries there,
    // a track's Engine row included).
    PendingChange::SourceStick stick;
    // The playlist gets tracks the target has already too, each with its
    // entry staged: it is not left empty when every import is left out. Of
    // what the staging put in, never of the rows alone: a track the target
    // has that the staging left out puts nothing into it (#513).
    bool othersOnTarget = false;
    // The playlist the tracks go into, as the target names it, and whether
    // the export makes it in some library: what the save names when every
    // import is left out.
    std::string playlist;
    bool makesPlaylist = false;
    // As ImportTarget has them, for a track read again.
    CoverReader pictureReader;
    CoverReader coverReader;
};
// What a save says when that stick cannot be read as a whole.
QString stickSourceUnreadable(const std::string &why);
// Why the stick there now (`now`, its strong id) is not taken for the one
// the tracks were read from (`staged`); empty when it may be. One never
// known for certain is not asked about (#114); one that was, and is not
// now, may be any stick.
QString stickSourceReplaced(const QString &staged, const QString &now);
// The analysis files as read (BackedUpAnalysis::anlzFiles), as one hash.
std::string analysisFilesStamp(const std::map<std::string, std::string> &files);

// `track` with its comment cut to `characters`: the one text that is long
// in real files (a tracklist, a licence), shortened in the row where a
// library refuses it whole.
domain::ImportedTrack withShorterComment(domain::ImportedTrack track, size_t characters = 250);

// Whether the analysis file `datBytes` (a .DAT) is of the audio file at
// `stickPath` ("/Contents/..."): its PPTH spells that place, zeros after
// the name taken for padding, case for case, both in Unicode's composed
// form (NFC). A copy of it under another place would have the players
// look for another file.
bool anlzNamesPlace(const std::string &datBytes, const std::string &stickPath);

// Whose an analysis file of a track on another stick is (anlzOwner()).
enum class AnlzOwner {
    // Its PPTH spells the track's place (anlzNamesPlace()).
    ThisPlace,
    // Its PPTH spells the place the track's file had before Library Health
    // found it moved, or put the spelling of its name right (#509): the
    // rows name the file where it is now, the analysis files keep the old
    // place. A copy of them names the new one (withAnlzPlace()).
    FormerPlace,
    // Its PPTH spells the place of another file, or none.
    AnotherFile,
    // Whether the place it spells holds another file cannot be told.
    CannotTell,
};

// Whether a track's analysis files were made for a file of the length its
// file has now (#509): Library Health may have found another version of
// the track where the file went missing (a radio edit, an extended mix).
enum class AnlzLength {
    Fits,
    DoesNotFit,
    // `audioSeconds` is not known, or the files say no length.
    Unknown,
};

// How far apart the length the analysis files say and the file's own may
// be for the one file. Measured 27 December 2026 on the fixtures:
// TagLib's length against the decoded samples of 50 MP3s (LAME and lavc
// padding, Xing and VBRI headers, MPEG-2, frame counts missing) differs
// by -0.026 s to +0.071 s; rekordbox's scroll waveform against TagLib's
// length by 0 to +0.031 s (13 MP3, FLAC and AIFF files); rekordbox's last
// beat lies at most 0.068 s past the end (1,161 tracks of the anonymized
// library, against their whole-second length). Two seconds is what track
// matching takes for the same length (MatchingPolicy::exactMatchSeconds()'s
// default, which Library Health's moved-file search uses too), some thirty
// times the worst of those, and far below what an edit or an extended mix
// changes. A fixed number, not the preference: what is measured here does
// not move with it.
inline constexpr double AnlzLengthToleranceSeconds = 2.0;

// `analysisFiles` by extension ("DAT", "EXT", "2EX"), against a file of
// `audioSeconds`, 0 or less where not known (or only guessed: a VBR MP3
// without a frame count). The .EXT's scroll waveform (PWV3, 150 entries a
// second) says the length: DoesNotFit where it is more than the tolerance
// longer or shorter. Without one, the .DAT's beat grid (PQTZ) says only
// that the file is at least as long as its last beat: DoesNotFit where
// that beat lies more than the tolerance past the end. Unknown where
// neither is there or readable.
AnlzLength anlzLength(const std::map<std::string, std::string> &analysisFiles, double audioSeconds);

// Whose the analysis file `bytes` is, of the analysis files `analysisFile`
// that the rows of the track at `stickPath` name on the stick at
// `stickRoot`. That a row of the track names it is what makes it the
// track's at all; the place its PPTH spells tells it apart from the
// analysis of another file:
// - the same name spelled otherwise (application::normalizedPathKey()
//   alike: only the case, or how an accent is stored, differs):
//   FormerPlace where that spelling opens no other file there
//   (paths::isRowOfFile()), AnotherFile where it does, CannotTell where
//   that cannot be told;
// - another name: FormerPlace where nothing is at that place, no row of
//   `listed` names a file there and `length` is not DoesNotFit (the file
//   found there may be another version of the track, of another length);
//   AnotherFile where something is, a row does or the length does not fit;
//   CannotTell where the place cannot be looked at, this computer cannot
//   open the name it lists there (nameTroubleAt(), a Mac), or `listed` is
//   null. A length that is Unknown objects to nothing, and proves nothing.
// AnotherFile also where `listed` has another track's rows naming
// `analysisFile` too, and for a place that is not a plain path below the
// stick's root ("..", a backslash, a colon).
//
// `whyNotTold`, where given, gets for CannotTell why, and what to do, as
// the end of a sentence for a person: "the stick could not be read at
// /Contents/... Check that the stick is in, then export the playlist
// again".
AnlzOwner anlzOwner(const std::string &bytes, const std::string &stickPath, const std::string &stickRoot,
                    const std::string &analysisFile, const ListedPlaces *listed, AnlzLength length,
                    std::string *whyNotTold = nullptr);

// `bytes`, an analysis file, with its PPTH naming `stickPath`, every other
// section as it was; nullopt where `bytes` is no analysis file with a
// PPTH, or `stickPath` cannot be written into one.
std::optional<std::string> withAnlzPlace(const std::string &bytes, const std::string &stickPath);

// The place an analysis file's PPTH spells, zeros after it taken off, as
// UTF-8; nullopt where it has none, or a broken one.
std::optional<std::string> anlzPlaceOf(const std::string &bytes);

// Why a track of another stick is left out whose only cues were read at a
// guessed sample rate (domain::anyCueAtAGuess(), #433).
inline constexpr const char *CuesWithoutAPlace =
    "only Engine DJ has cue points for it, and the sample rate of its file could not be read, so where they belong is "
    "not known";

class ImportTrackChange : public PendingChange
{
public:
    // `sourceFile`: the file on the computer, as the bytes of its path (a
    // name that is not UTF-8 does not survive a QString). `stickRoot`: the stick as it
    // is mounted now; `track.stickPath` is the file's place under it.
    // `pioneerRoot` and `enginePath` as every change takes them, empty for
    // a library the stick does not have. `libraries`: "rekordbox",
    // "onelibrary", "engine".
    ImportTrackChange(std::string sourceFile, QString stickRoot, QString pioneerRoot, QString enginePath,
                      domain::ImportedTrack track, QStringList libraries, int itemCountHint);

    // The source file has a picture in its tags: apply() reads it with
    // `reader` and gives the track that cover in every library. For
    // rekordbox's two the pictures go under /PIONEER/Artwork/ by the id
    // of the artwork row made for them (aN.jpg and aN_m.jpg for
    // export.pdb, bN.jpg and bN_m.jpg for OneLibrary); for Engine the
    // large one goes into the library's own storage. One cover per
    // track: two tracks of one album each get their own files.
    //
    // A picture that cannot be read by then, or whose file name on the
    // stick is taken, is no cover and no failure. Without a reader the
    // track gets none.
    void setCover(CoverReader reader) { m_coverReader = std::move(reader); }
    bool withCover() const { return static_cast<bool>(m_coverReader); }

    // The file's analysis, made before the save: apply() then writes
    //   - for rekordbox's libraries, new analysis files (.DAT, .EXT,
    //     .2EX, infrastructure::rekordbox::buildAnlzFiles) in a free
    //     folder under /PIONEER/USBANLZ/, named in both rows, with the
    //     beat grid moved onto rekordbox's timeline (an MP3's lead-in)
    //     and no cues;
    //   - for Engine, grid and overview waveform into the new row through
    //     the analysis writer the beat grid copy uses, which marks the
    //     row analysed.
    // The rows' tempo is then the grid's, not the tag's. A track
    // without a grid (none found, or an MP3 whose lead-in cannot be
    // read, which has no known place on rekordbox's timeline) gets
    // waveforms in rekordbox's files and nothing in Engine, whose row
    // stays for the player to analyse. With the MP3 timing correction
    // switched off in Preferences the grid of an MP3 is written as
    // decoded, which is Engine's timeline and not rekordbox's. Without
    // an analysis the track goes in unanalysed, as before.
    //
    // A folder whose files are on the stick is never written into; with
    // none found free, or a USBANLZ folder that cannot be read to its
    // end, the track gets no analysis files and the log says so.
    //
    // An analysis that went into a library, and says what made it
    // (ImportAnalysis::provenance), is recorded in the stick's analysis
    // ledger once the save has committed (analysis_ledger_record.hpp),
    // with the grid each library holds afterwards.
    //
    // A file that is another size, or was last changed at another time
    // (more than 2 seconds apart, and not exactly one hour), at the save
    // than the provenance says it was when analysed was replaced on the
    // computer since: it is imported as a file nobody analysed (no grid,
    // no waveform, no analysis files, its tempo and key as its tags give
    // them, no ledger entry), and the save's log says so. So is a file
    // whose analysis has no provenance.
    void setAnalysis(std::shared_ptr<const ImportAnalysis> analysis);
    bool analysed() const { return static_cast<bool>(m_analysis); }
    // Why the track goes onto the stick without a beat grid from
    // Seabass's analysis (NotAnalysedWhy), where the import asked for one
    // and the analysis made none; empty otherwise. The save counts the
    // tracks that landed so in its summary, with those whose analysis it
    // left out for a file replaced since, apart.
    void setNotAnalysed(std::string why) { m_notAnalysed = std::move(why); }
    const std::string &notAnalysed() const { return m_notAnalysed; }
    const std::shared_ptr<const ImportAnalysis> &analysis() const { return m_analysis; }

    // The source file is the file at track().stickPath: it gets its rows
    // where it is. It has to be there when the change is applied, and of
    // the size and time it has now: tags and analysis are of that file.
    // Never with setStickSource() or setCopiedAhead().
    void takeInPlace();
    bool inPlace() const { return m_inPlace; }

    // The file is a track on another stick (StickTrackSource): apply()
    // copies that stick's analysis files into the folder the players
    // compute from the track's path on this stick (anlzFolderFor()) and
    // names them in both rekordbox rows (OneLibrary's
    // cue table filled from them), gives the Engine row that stick's cues
    // and its Engine analysis (or, where it has no Engine row, the grid
    // and waveforms of its analysis files), and writes no ledger entry:
    // the analysis is not one Seabass made here. Not with setAnalysis().
    // A .DAT whose PPTH names another place than track().stickPath fails
    // the change before anything is written, unless it is the place the
    // file had before (anlzOwner()): the copy then names track().stickPath. Nothing is written to the
    // other stick. The file's size and time are noted here, when it is
    // staged: a file another size or time at the save (a restore of that
    // stick, another program) fails the change before anything is read,
    // since the staged cues and fields may not be its own (#342).
    //
    // With source.moment: where the other stick changed since, its cues,
    // fields and cover are the ones there at the save, put over `asTagged`
    // (the track before fieldsOver()). A track gone from there or
    // unreadable is left out (ChangeOutcome::leaveAlone, a note says why)
    // and the others go on; a stick unreadable as a whole refuses the save.
    void setStickSource(StickTrackSource source, std::optional<domain::ImportedTrack> asTagged = std::nullopt);
    // Whether this save left the import of `file` (on the stick) out.
    static bool leftOut(SaveContext &ctx, const std::string &file);

    // The audio file is on the stick already, copied ahead of the save
    // (infrastructure::track_import::CopyAhead) under its waiting name:
    // apply() renames it into its place instead of copying the file
    // again. Taken only for this change's destination, once flushed, and
    // when the file still has the size and digest it was copied with;
    // otherwise the copy ahead is dropped (said in the log, the waiting
    // file removed) and the track is copied from the computer, so the
    // change fails only when that file is gone too. So is one gone by
    // the time it is renamed. Its size
    // and time stand for the source's in the rows and against the
    // analysis. A failed save or Undo removes the file at its place, as
    // for one copied in the save. Without this, apply() copies as before.
    void setCopiedAhead(infrastructure::track_import::CopiedAhead copied) { m_copiedAhead = std::move(copied); }
    // The copy ahead goes (its CopyAhead let go of it, or took it off):
    // apply() copies from the computer again.
    void clearCopiedAhead() { m_copiedAhead.reset(); }
    bool hasCopiedAhead() const { return m_copiedAhead.has_value(); }
    const std::optional<StickTrackSource> &stickSource() const { return m_stickSource; }

    // Why the libraries named would refuse a row for `track`, a file of
    // `fileSizeBytes`, for what it is; empty when none would. What
    // apply() asks before it copies, for a caller that plans: a file
    // refused here is left out of the save rather than failing it.
    // `withAnalysisFile`: asked for a row that names an analysis file.
    static std::string rowRefusal(const domain::ImportedTrack &track, const QStringList &libraries,
                                  std::uint64_t fileSizeBytes, bool withAnalysisFile = false);

    static QString idFor(const std::string &stickPath);
    // What ties the playlist changes of this track to it.
    static QString unitKeyFor(const std::string &stickPath);

    QString id() const override;
    QString owner() const override { return importOwner(); }
    // Browse stages it beside its playlist edits, which are "addcue"'s:
    // one save holds the changes of one page.
    static QString importOwner() { return QStringLiteral("addcue"); }
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList unitKeys() const override;
    QStringList formatsTouched() const override;
    // The source file (none for a file taken in place: the stick being
    // saved is no source), and for a track from another stick that stick's
    // PIONEER folder, analysis file, cover and Engine Library folder.
    QStringList sourcePaths() const override;
    QStringList libraryReadPaths() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    QString refusalBeforeSave(SaveContext &ctx) override;
    SourceStick sourceStick() const override
    {
        return m_stickSource && m_stickSource->moment ? m_stickSource->moment->stick : SourceStick{};
    }
    bool notesWhyLeftAlone() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;
    // export.pdb only through sharedPdbRows().
    bool sharesHeldWrites() const override;
    // The file on the stick once a row of it was made in any library: each
    // new row carries the genre of the file's tag, none included (#368).
    std::vector<std::string> genresWritten() const override;

    // The file on the stick: where it is, or will be.
    std::string destinationFile() const;
    // The file on the computer, and the track as its rows will describe
    // it (the analysis's tempo and key in it once setAnalysis() has run).
    const std::string &sourceFile() const { return m_sourceFile; }
    const domain::ImportedTrack &track() const { return m_track; }
    // After an apply() that succeeded: the ids of the new rows, 0 or -1
    // for a library that was not written. They name rows only while the
    // save that made them stands.
    std::uint32_t deviceLibraryId() const { return m_deviceLibraryId; }
    std::int64_t oneLibraryId() const { return m_oneLibraryId; }
    std::int64_t engineId() const { return m_engineId; }
    // After an apply() with an analysis: whether Engine's row took it and
    // is marked analysed.
    bool engineAnalysed() const { return m_engineAnalysed; }

private:
    // apply() without its last word: what it says, with the source named
    // by its file name only (texts of a save go into the stick's log).
    ChangeOutcome applyToStick(SaveContext &ctx);
    QString sourceName() const;
    std::string m_sourceFile;
    QString m_stickRoot;
    QString m_pioneerRoot;
    QString m_enginePath;
    domain::ImportedTrack m_track;
    QStringList m_libraries;
    int m_itemCountHint = 1;
    bool m_inPlace = false;
    CoverReader m_coverReader;
    std::shared_ptr<const ImportAnalysis> m_analysis;
    std::optional<StickTrackSource> m_stickSource;
    std::optional<domain::ImportedTrack> m_asTagged;
    // The source's size and modification time when setStickSource() was
    // called; nullopt where they could not be read then.
    void noteStagedSource();
    std::optional<std::uintmax_t> m_stagedSourceSize;
    std::optional<std::int64_t> m_stagedSourceMtime;
    std::optional<infrastructure::track_import::CopiedAhead> m_copiedAhead;
    std::string m_notAnalysed;
    std::uint32_t m_deviceLibraryId = 0;
    std::int64_t m_oneLibraryId = -1;
    std::int64_t m_engineId = -1;
    bool m_engineAnalysed = false;
    // The track's key is the analyser's: its tags named none.
    bool m_keyFromAnalysis = false;
    // The tempo its tags give, before an analysis replaced it: the row's
    // when the file was replaced after it was analysed.
    double m_tagBpm = 0.0;
    // The stick root the analysis ledger is kept under, as Analyse again
    // finds it.
    std::string ledgerStickRoot() const;
};

}  // namespace seabass::gui
