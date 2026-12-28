// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include <optional>

#include "application/ports/cue_writer.hpp"
#include "domain/cue_label.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"

namespace seabass::infrastructure::rekordbox
{

// Writes hot cues into a rekordbox USB export by rewriting the target
// track's ANLZ .EXT file's PCO2 (hot cues) section -- see
// anlz_cue_codec.hpp for the format confidence notes and
// anlz_file.hpp for why this can be done safely without touching any
// section we don't understand. export.pdb itself is never modified: cue
// data lives entirely in the ANLZ files.
//
// This is the least-proven part of the whole project (see the plan's
// Risks section) -- validated so far by round-tripping real files
// byte-for-byte and cross-checking newly written cues with the
// independent, existing Kaitai-based reader, but NOT yet verified against
// real rekordbox software or real CDJ/XDJ hardware. Treat output as
// untrusted for a real gig until you've confirmed that yourself.
// Every file writeHotCues() may write for one track, in the order it
// writes them: the .EXT always, the .DAT when the track has one.
//
// Exists so a caller cannot back up less than the write touches. It used
// to be one file, so every backup site named extAnlzPath() directly;
// when the legacy lists brought the .DAT in, all eight of those sites
// were suddenly backing up too little, and a failed save could no longer
// be rolled back whole. One function now answers the question, and
// add_cue_mirror_failure_test is what noticed.
std::vector<std::string> rekordboxCueFilesFor(const std::string &pioneerRoot, const std::string &analyzePath);

// Whether the writer takes those files as they are: one that is missing
// (the .EXT), cut short or no analysis file stops its track's write.
bool canWriteCueFiles(const std::string &pioneerRoot, const std::string &analyzePath);

// What state a list of cue files is in, told apart by what happens when
// each is opened, not by the text of an exception: every file there,
// opens, reads and holds a valid analysis file (Writable); or one is
// there and reads but its bytes are not a valid analysis file -- 0
// bytes, cut off, wrong content (Damaged); or one is missing, does not
// open or gives a read error, a short read included (Unreadable).
// Unlike canWriteCueFiles(),
// which answers only "can the writer take them", this says which of
// the two failures it is: a damaged file is left alone by the caller,
// an unreadable one is not -- the writer throws on it and the save
// fails. If one file is damaged and another does not open, Unreadable
// wins.
enum class CueFileState
{
    Writable,
    Damaged,
    Unreadable,
};
CueFileState cueFilesState(const std::vector<std::string> &files);

// The cues of `cues` the analysis files can hold, in order: every cue
// but one whose position, or a loop's end, is before the start of the
// track, not a time at all, or past what the files' unsigned 32-bit count
// of milliseconds holds. Such a cue is junk to domain::isJunkCue whatever
// the user prefers. The OneLibrary writer leaves out the same ones, so its
// table and the files agree. Neither writer has a result to say so in:
// cuesWithNoPlace() counts them, and a save records them in its log
// (gui recordCuesLeftOut()).
std::vector<domain::CuePoint> writableCues(const std::vector<domain::CuePoint> &cues);

// The cues writableCues() leaves out, counted by why: each cue once, by
// its position first, then a loop's end.
struct CuesWithNoPlace
{
    std::size_t beforeStart = 0;
    std::size_t notATime = 0;
    std::size_t pastTheField = 0;
    std::size_t total() const { return beforeStart + notATime + pastTheField; }
};
CuesWithNoPlace cuesWithNoPlace(const std::vector<domain::CuePoint> &cues);

// A cue of the list being written that is a cue of the file moved: the
// same cue (kind, pad, loop or not) at another place. Every writer keeps
// the stored bytes of a cue it can tell was moved (see
// writeCuesToAnalysisFile()); naming it settles what the files cannot.
// Whole milliseconds, as the files hold them.
struct MovedCue
{
    bool hot = false;
    uint32_t hotCueNumber = 0;  // 0 for a memory cue
    bool isLoop = false;
    uint32_t fromMs = 0;
    uint32_t fromLoopEndMs = 0;
    uint32_t toMs = 0;
    uint32_t toLoopEndMs = 0;
};
// The cues of `after` that are `before`'s at another place, the two lists
// index for index (one made from the other by moving cues).
std::vector<MovedCue> movedCues(const std::vector<domain::CuePoint> &before, const std::vector<domain::CuePoint> &after);

class RekordboxCueWriter : public application::CueWriter
{
public:
    explicit RekordboxCueWriter(std::string pioneerRoot);

    // Same, but answering "which analysis file is this track's?" from an
    // index built once instead of by re-parsing export.pdb per call. The
    // index must outlive this writer and must have been built from the
    // same catalog; a save owns one and hands it to every writer it makes.
    // Passing nothing keeps the old per-call lookup, which is what the
    // single-shot callers (the command line, the waveform reader) want.
    RekordboxCueWriter(std::string pioneerRoot, const AnlzPathIndex *pathIndex);

    // Writes the .EXT and, when its lists change, the .DAT, reading each
    // back afterwards. A file that does not read back as written, or
    // holds a legacy list outside the surveyed shape, is put back as it
    // was (with the .EXT too, when the .DAT failed) and the call throws
    // naming it. A cue at a negative position (or a loop ending at
    // one) is left out: the files hold unsigned milliseconds, and such
    // a cue is junk that points nowhere in the track.
    void writeHotCues(const std::string &trackSourceId, const std::vector<domain::CuePoint> &cues) override;

    // The same write, for the analysis file a catalog row names
    // ("/PIONEER/USBANLZ/.../ANLZ0000.DAT") rather than an export.pdb id.
    // writeHotCues() is this after its lookup; OneLibrary's rows name
    // their files through content.analysisDataFilePath, often the very
    // file a DeviceLibrary row names, and their cues go through here so
    // that both catalogs' cues are written by one writer.
    //
    // OnlyIfChanged writes each file only when its bytes change, and
    // returns false when neither does; for a caller that may be writing
    // cues the file already holds (OneLibrary's half of a save whose
    // DeviceLibrary half just wrote the same file). Throws, as
    // writeHotCues() does, when the .EXT is not there.
    //
    // beforeWrite, when set, is called once with the files about to be
    // written (absolute paths), after nothing is left to decide and before
    // the first byte goes out: where a caller backs them up, or keeps
    // their bytes to put back should its own later step fail. A throw
    // from it stops the write with nothing written.
    enum class Rewrite { Always, OnlyIfChanged };
    using BeforeWrite = std::function<void(const std::vector<std::string> &files)>;
    //
    // A cue of the list that is a cue of the file keeps its stored bytes
    // (name, colour and colour id, a loop's length in beats) at its new
    // place, in the PCO2 and the legacy lists alike (#239). It is one when
    // its kind, pad and loop flag are an entry's and
    //   - it is at that entry's place, or less than
    //     domain::CueFallbackToleranceMs from it (Sync's "the same cue"
    //     when no tempo helps), whatever name the list gives it: a name
    //     from another library never goes over the stored one; or
    //   - it has that entry's name, in any colour, or with no name its
    //     colour, however far it went; or
    //   - `moved` names the two.
    // Any other cue is new and encoded afresh. A colour the list gives a
    // kept cue is written into its entry.
    bool writeCuesToAnalysisFile(const std::string &analyzePath, const std::vector<domain::CuePoint> &cues,
                                 Rewrite rewrite = Rewrite::Always, const BeforeWrite &beforeWrite = {},
                                 const std::vector<MovedCue> &moved = {});
    // writeHotCues() with such cues named.
    void writeHotCuesMoved(const std::string &trackSourceId, const std::vector<domain::CuePoint> &cues,
                           const std::vector<MovedCue> &moved);

    // Runs after each file is written, before it is read back, so a test
    // can damage a file there. Empty to turn it off.
    static void setAfterWriteForTesting(std::function<void(const std::string &path)> hook);

    // On: every cue written gets its name (CuePoint::comment) as its
    // entry's comment, an empty name taking a comment away, and exactly
    // its colour, none or a colour id included; the rest of a carried
    // entry's bytes as they were. Off, the default: a carried entry keeps
    // the comment it has and a fresh one gets none, whatever the name. Put
    // Back turns it on.
    void setWritesCueNames(bool on) { m_writesCueNames = on; }
    bool writesCueNames() const { return m_writesCueNames; }

    // On: an entry Seabass encoded without a name (isBareSeabassEntry())
    // gets the list's name, and its colour where it has none. Every other
    // entry as with both off. For Restore original analysis (#239).
    void setGivesLostNamesBack(bool on) { m_givesLostNamesBack = on; }

    // On: a new entry gets the list's name and its exact colour, a colour
    // id included; one Seabass encoded without a name gets them as with
    // setGivesLostNamesBack(). Any other keeps its name. For a list of the
    // DJ's own cues from elsewhere: a backup, another copy (#281).
    void setNamesNewCues(bool on) { m_namesNewCues = on; }

    // On: a carried entry gets the name domain::keptCueName() says: its own
    // where the DJ typed it, unless the list's was decided on; otherwise the
    // list's, where that one is typed. Never none for one it has. For a
    // sync (#549).
    void setKeepsTypedNames(bool on) { m_keepsTypedNames = on; }

    // Hot cue pad `pad` (1 to 8) alone, in the list newer players read and
    // in the one older players do (#102): `cue`'s entry in both, nothing for
    // a pad to be free. Every other entry and byte of the lists stays,
    // where the two disagree as well: no list is built from the other.
    //
    // With `moves` each list's entry keeps its bytes but the place, and in the
    // newer list the name and colour `label` has; otherwise, and in a list
    // without one, the entry is new, with the cue's name and exact colour. A
    // new one of the older list goes where rekordbox has it: pads 1 to 3 in the
    // .DAT, 4 to 8 in the .EXT, in the order the list runs. Only a file whose
    // bytes change is written, with the read-back and the put-back of
    // writeCuesToAnalysisFile(); false when neither does. Throws, writing
    // nothing, without both files, on a damaged list, and on a pad a list has
    // twice (hotCuePadOf()).
    bool writeHotCuePad(const std::string &analyzePath, int pad, const std::optional<domain::CuePoint> &cue, bool moves,
                        const domain::CueLabel &label = {}, const BeforeWrite &beforeWrite = {});

    // The cue on hot cue pad `pad` in another name or colour (#102): every
    // other byte of its entry stays, its place among them, which the two
    // lists can have apart. Only in the list newer players read: the older
    // one holds neither. Written, and refused, as writeHotCuePad() is, and
    // refused for a pad the newer list does not have.
    bool labelHotCuePad(const std::string &analyzePath, int pad, const domain::CueLabel &label,
                        const BeforeWrite &beforeWrite = {});

    // Hot cue pad `pad` where it holds a hot cue and a loop, as a Sync of an
    // Engine track with both under one number leaves it (#516): its loop to
    // pad `toPad`, or one of the two taken away. In the list newer players
    // read and in the one older players do; an entry that stays keeps every
    // byte, a moved loop all but its pad, and in the older list it goes where
    // rekordbox keeps that pad (1 to 3 in the .DAT, 4 to 8 in the .EXT). The
    // memory lists are not touched. Written with the read-back and put-back
    // of writeCuesToAnalysisFile(). Throws, writing nothing, without both
    // files, on a damaged list, where a list holds two hot cues or two loops
    // on the pad or only one of the two, and for a `toPad` that holds
    // anything. Returns false, writing nothing, for files split as asked
    // already: DeviceLibrary and OneLibrary can name one analysis file.
    enum class PadSplit
    {
        MoveLoop,
        KeepHot,
        KeepLoop,
    };
    bool splitHotCuePad(const std::string &analyzePath, int pad, PadSplit split, int toPad = 0,
                        const BeforeWrite &beforeWrite = {});

private:
    std::optional<std::string> analyzePathFor(uint32_t trackId) const;

    std::string m_pioneerRoot;
    const AnlzPathIndex *m_pathIndex = nullptr;
    bool m_writesCueNames = false;
    bool m_givesLostNamesBack = false;
    bool m_namesNewCues = false;
    bool m_keepsTypedNames = false;
};

// What a track's two analysis files have on one hot cue pad.
struct PadInLists
{
    std::optional<domain::CuePoint> newer;  // PCO2: what newer players show
    std::optional<domain::CuePoint> older;  // PCOB, of either file: older ones
    bool twice = false;                     // a list has more than one there
    // Where a list holds one hot cue and one loop on the pad (#516), `newer`
    // or `older` is the hot cue and this its loop.
    std::optional<domain::CuePoint> newerLoop;
    std::optional<domain::CuePoint> olderLoop;
    // A list has two hot cues there, two loops, or more than two.
    bool twiceOfAKind = false;

    bool any() const { return newer || older; }
    // A hot cue and a loop on the pad, in every list that has anything there
    // and in one at least, and nothing else.
    bool cueAndLoop() const
    {
        const bool newerBoth = newer && newerLoop;
        const bool olderBoth = older && olderLoop;
        return twice && !twiceOfAKind && (newerBoth || olderBoth) && (newerBoth || !newer) && (olderBoth || !older);
    }
};
// Pads 1 to 8, each file read once.
using PadsInLists = std::array<PadInLists, 8>;
// Nothing when a cue list of either file is damaged, any of them: what it
// holds cannot be told. Throws when a file cannot be read.
std::optional<PadsInLists> hotCuePadsOf(const std::string &pioneerRoot, const std::string &analyzePath);
// One of them.
std::optional<PadInLists> hotCuePadOf(const std::string &pioneerRoot, const std::string &analyzePath, int pad);

// The bytes of a .DAT with `cues`, its .EXT's, in its legacy lists: hot cues
// 1 to 3 and the memory cues, and no other cue the lists had. One that is
// where the list has it keeps its bytes.
std::string withLegacyCues(const std::string &dat, const std::vector<domain::CuePoint> &cues);

// Why the analysis file at `path` is not what was just written to it, or
// nothing when it is: the same bytes, every section's length inside the
// file, and every legacy cue list one the codec's strict check passes.
// The check every write of an analysis file ends with, the writer's own
// and the cue list audit's repair alike. Runs the hook
// RekordboxCueWriter::setAfterWriteForTesting() set first.
std::optional<std::string> analysisFileReadBackProblem(const std::string &path, const std::string &intended);

}  // namespace seabass::infrastructure::rekordbox
