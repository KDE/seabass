// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/presence.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"

#include <chrono>
#include <cmath>
#include <thread>
#include <tuple>

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <functional>
#include <filesystem>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

#include "application/path_key.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/log_bytes.hpp"
#include "domain/cue_tolerance.hpp"
#include "domain/import_field_checks.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::onelibrary
{

namespace fs = std::filesystem;
using domain::CuePoint;

namespace
{

// Converts an absolute (or mixed-separator, e.g. "H:\/Contents/...")
// track file path into the slash-normalized, stick-root-relative form
// exportLibrary.db's content.path column uses, confirmed against a
// real stick's data during development, e.g.
// "/Contents/Artist/Track/01_Artist-Track.mp3".
std::string toContentPath(const std::string &stickRoot, const std::string &trackPath)
{
    // Trailing whitespace is not part of a filename. rekordbox's pdb
    // stores strings in fixed-length fields and pads them, so a path read
    // back from export.pdb can arrive space-padded -- and an unpadded
    // lookup then finds no content row and writes nothing, silently.
    // Windows does not permit a trailing space in a filename anyway, so
    // there is no file this could wrongly match.
    std::string filePath = trackPath;
    while (!filePath.empty() && (filePath.back() == ' ' || filePath.back() == '\t')) {
        filePath.pop_back();
    }

    // The file's own spelling below the root, from the strings alone, as
    // export.pdb's lookup makes it (#180): through the filesystem it was
    // the disk's letter case on Windows under MSVC, and the exact rows
    // contentIdsMatching() takes, alone, were then the rows in the disk's
    // spelling rather than those the caller named; and a path stored by
    // addTrack() or setTrackPath() took the disk's letters there and the
    // caller's elsewhere.
    if (const std::optional<std::string> below = paths::spellingBelowStickRoot(stickRoot, filePath)) {
        return *below;
    }
    // Not below the stick root as spelled (beside the stick, on another
    // drive, or the stick given through a link): a path no row holds,
    // which addTrack() refuses by its "/../".
    std::string spelled = pathToGenericUtf8(pathFromUtf8(filePath));
    std::replace(spelled.begin(), spelled.end(), '\\', '/');
    return "/.." + std::string(spelled.empty() || spelled.front() != '/' ? "/" : "") + spelled;
}

// A file beside the stick comes out of toContentPath() as
// "/../somewhere": a row no player can follow. Throws
// std::invalid_argument naming `filePath` for one.
void refuseBesideStick(const std::string &contentPath, const std::string &filePath)
{
    if (("/" + contentPath + "/").find("/../") != std::string::npos) {
        throw std::invalid_argument("onelibrary: " + filePath + " is not on the stick");
    }
}

}  // namespace

namespace
{

// A LIKE pattern (escaped with '\') meeting every stored path whose
// normalizedPathKey has `part` as one of its parts, for a part in ASCII;
// nothing for an empty part or one that is not ASCII, whose other
// spellings LIKE cannot fold. For a lookup that compares keys and would
// otherwise take the key of every row in the table, once per change of
// a save: a key costs tens of microseconds, a real stick has thousands
// of rows, and a save a thousand changes.
//
// Why it meets them all: normalizedPathKey trims the end, turns '\'
// into '/', drops "." and ".." parts, composes combining marks and
// lowercases. None of that makes a part that was not in the path: a part
// of the key stands in the stored path as it is, but for letter case. In
// ASCII that is the case LIKE does not tell apart, and neither composing
// nor lowercasing makes ASCII of what was not. So the rows it leaves out
// are rows the key would refuse, and the key still decides for the rest.
//
// It rests on two things about SQLite. LIKE folds ASCII case, and only
// while PRAGMA case_sensitive_like is off: nothing in Seabass sets it, and
// a connection is the writer's own. And LIKE reads text: a value stored
// as a BLOB would match nothing on a build with
// SQLITE_LIKE_DOESNT_MATCH_BLOBS. Seabass writes these columns as text,
// and nothing says rekordbox does not, but nothing says it does either,
// so the queries match on the column cast to text (PathLike,
// AnalysisPathLike), which a BLOB holding a path reads as the path.
std::optional<std::string> likeAnyPathWithPart(const std::string &part)
{
    if (part.empty() || std::any_of(part.begin(), part.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
        return std::nullopt;
    }
    std::string pattern = "%";
    for (const char c : part) {
        if (c == '%' || c == '_' || c == '\\') {
            pattern += '\\';
        }
        pattern += c;
    }
    return pattern + "%";
}

// The WHERE clauses matching a pattern of likeAnyPathWithPart(), bound as
// the statement's first parameter. NULL matches neither.
constexpr const char *PathLike = "CAST(path AS TEXT) LIKE ? ESCAPE '\\'";
constexpr const char *AnalysisPathLike = "CAST(analysisDataFilePath AS TEXT) LIKE ? ESCAPE '\\'";

// The last part of a key (normalizedPathKey), and the one before it.
std::string lastPartOf(const std::string &key)
{
    const size_t slash = key.rfind('/');  // path-ok: a file path key, not a playlist
    return slash == std::string::npos ? key : key.substr(slash + 1);
}

std::string parentPartOf(const std::string &key)
{
    const size_t slash = key.rfind('/');  // path-ok: a file path key, not a playlist
    return slash == std::string::npos ? std::string() : lastPartOf(key.substr(0, slash));
}

// Every content row whose stored path is `pathKey` by normalizedPathKey,
// in whatever spelling the key folds, oldest first: none for an empty
// key. Unlike contentIdsMatching() it neither prefers the exact spelling
// nor refuses two, for a caller asking which rows are of one file rather
// than which to write.
std::vector<int64_t> contentIdsWithPathKey(SqlCipherDb &db, const std::string &pathKey)
{
    std::vector<int64_t> ids;
    if (pathKey.empty()) {
        return ids;
    }
    SqlCipherStatement scan(db, "SELECT content_id, path FROM content WHERE " + std::string(PathLike)
                                    + " ORDER BY content_id");
    scan.bindText(1, likeAnyPathWithPart(lastPartOf(pathKey)).value_or("%"));
    while (scan.step()) {
        if (application::normalizedPathKey(scan.columnText(1)) == pathKey) {
            ids.push_back(scan.columnInt64(0));
        }
    }
    return ids;
}

// The stick a lookup by another spelling asks whose file a row names.
struct AskedStick
{
    const std::string &root;
    paths::FolderNames &folders;
};

// For the lookups of a removal, which take a row by its key alone and ask
// about it themselves (removedRowIsAnotherFile(), keptRowOf()).
constexpr const AskedStick *ByKeyAlone = nullptr;

// Which of `spellings`, stored paths of one key none of which is
// `contentPath`, is that file's.
struct OtherSpelling
{
    std::optional<std::string> path;  // none: the file is not listed
    bool several = false;             // two or more are; `path` is none then
    bool unsure = false;              // one may be another file's instead

    // Which rows are the file's is not known, which is not "none is".
    bool undecided() const { return several || (unsure && !path); }
};

OtherSpelling otherSpellingOf(const std::set<std::string> &spellings, const std::string &contentPath,
                              const AskedStick *stick)
{
    const auto onStick = [&](const std::string &path) { return rekordbox::trackFilePathOnStick(stick->root, path); };
    OtherSpelling found;
    for (const std::string &stored : spellings) {
        const std::optional<bool> same = stick
            ? paths::isRowOfFile(onStick(stored), onStick(contentPath), stick->folders)
            : std::optional<bool>(true);
        if (same == std::optional<bool>(false)) {
            continue;
        }
        if (!same) {
            found.unsure = true;
            continue;
        }
        found.several = found.several || found.path;
        found.path = stored;
    }
    if (found.several) {
        found.path.reset();
    }
    return found;
}

// The content rows whose path names `contentPath` the way the stick's
// filesystem does, oldest first; empty when none does.
//
// The exact spelling first, and only it when there is one. Otherwise any
// row whose path differs only as FAT32 and exFAT do not tell apart:
// letter case and combining marks, by normalizedPathKey (path_key.hpp).
// SHAKEDOWN_8's exportLibrary.db lists "/Contents/Akki (De)/Midnight/"
// for a folder spelled "AKKI (DE)" on the stick and in export.pdb and
// Engine; an exact match found no row and stopped a save partway. The
// fold is the app's own rather than SQLite's NOCASE, which folds ASCII
// only, while exFAT folds "Ö" as well as "O".
//
// The fallback keys only the rows whose path holds the file's name
// (likeAnyPathWithPart()), and only for a file the exact lookup missed:
// a mirror asks for every file OneLibrary does not list (635 of 1118 on
// one real stick), and keying the whole table each time is a few
// thousand keys a file.
//
// The key folds more than a filesystem does: two files can stand side by
// side under one (#473). So a row in another spelling is taken only while
// `stick` says it is this file's (paths::isRowOfFile()). Asked only then,
// never for an exact spelling: a few looks at the two paths, and a listing
// of their folder, kept for the next file in it.
//
// Rows in two or more other spellings are not chosen between: nothing
// says which of them the player reads, so this answers "none", as it did
// before it folded anything, and `other` says so when given; also of a row
// the stick cannot tell, which is never taken (#479).
std::vector<int64_t> contentIdsMatching(SqlCipherDb &db, const std::string &contentPath, const AskedStick *stick,
                                        OtherSpelling *other = nullptr)
{
    std::vector<int64_t> ids;
    {
        SqlCipherStatement find(db, "SELECT content_id FROM content WHERE path = ? ORDER BY content_id");
        find.bindText(1, contentPath);
        while (find.step()) {
            ids.push_back(find.columnInt64(0));
        }
    }
    if (!ids.empty()) {
        return ids;
    }
    const std::string wanted = application::normalizedPathKey(contentPath);
    if (wanted.empty()) {
        return ids;
    }
    std::vector<std::pair<int64_t, std::string>> rows;
    std::set<std::string> spellings;
    {
        SqlCipherStatement scan(db, "SELECT content_id, path FROM content WHERE " + std::string(PathLike)
                                        + " ORDER BY content_id");
        scan.bindText(1, likeAnyPathWithPart(lastPartOf(wanted)).value_or("%"));
        while (scan.step()) {
            std::string path = scan.columnText(1);
            if (application::normalizedPathKey(path) == wanted) {
                spellings.insert(path);
                rows.emplace_back(scan.columnInt64(0), std::move(path));
            }
        }
    }
    const OtherSpelling spelling = otherSpellingOf(spellings, contentPath, stick);
    if (other) {
        *other = spelling;
    }
    for (const auto &[id, path] : rows) {
        if (path == spelling.path) {
            ids.push_back(id);
        }
    }
    return ids;
}

// Every content row of the file at `contentPath`, oldest first; see
// contentIdsMatching() for which rows those are. A real exportLibrary.db
// can list one file under more than one row (193 files on RV2), and the
// reader shows whichever it meets, so a write meant for the file has to
// reach all of them.
std::vector<int64_t> contentIdsAt(SqlCipherDb &db, const std::string &contentPath, const AskedStick *stick)
{
    OtherSpelling other;
    std::vector<int64_t> ids = contentIdsMatching(db, contentPath, stick, &other);
    if (other.several) {
        throw OneLibraryRowInTwoSpellings("onelibrary: content rows name " + contentPath + " in two spellings");
    }
    if (other.undecided()) {
        throw OneLibraryRowNotTold("onelibrary: a content row may name " + contentPath
                                   + " or another file of almost the same name");
    }
    if (ids.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row for path " + contentPath);
    }
    return ids;
}

// The analysis files the rows `contentIds` name, each once, in the
// catalog's own spelling ("/PIONEER/USBANLZ/.../ANLZ0000.DAT"). Rows of
// one file usually name one analysis file, but nothing makes them, so a
// write meant for the file reaches every one they name. Empty for a
// database whose content table has no analysisDataFilePath column.
std::vector<std::string> analysisFilesOf(SqlCipherDb &db, const std::vector<int64_t> &contentIds, bool hasColumn)
{
    std::vector<std::string> files;
    if (!hasColumn) {
        return files;
    }
    for (int64_t contentId : contentIds) {
        SqlCipherStatement find(db, "SELECT analysisDataFilePath FROM content WHERE content_id = ?");
        find.bindInt64(1, contentId);
        if (find.step()) {
            std::string file = find.columnText(0);
            if (!file.empty() && std::find(files.begin(), files.end(), file) == files.end()) {
                files.push_back(std::move(file));
            }
        }
    }
    return files;
}

// One cue table row as it was before a rewrite, for keeping its cue_id
// (#452): the hot cue bank lists name a cue by its cue_id, so a cue row
// deleted and inserted again leaves every bank it was in. Also one cue as
// it is written: cueId unused.
struct StoredCueRow
{
    int64_t cueId = 0;
    int64_t kind = 0;  // 0 for a memory cue, otherwise the hot cue slot
    int64_t inUsec = 0;
    int64_t outUsec = 0;
    bool isLoop = false;
    int64_t colour = 0;  // colorTableIndex
    std::string comment;
};

// Two places less than this apart are one moment: a table may hold
// microseconds (4.000260 s) where the list holds whole milliseconds (4.000).
constexpr int64_t SameMomentUsec = 1000;

// The row of `before` each cue of `written` is written over, keeping its
// cue_id; nothing for a cue written as a new row, whose old row (if any)
// then goes with its bank links, and that is said. Each row is taken
// once, in this order:
// 1. a row of the same kind (memory, or the same slot) at the same moment
//    (under SameMomentUsec), the nearest first, a cue and a loop kept
//    apart when both are there;
// 2. a hot cue: a hot cue row of another slot at the same moment. The bank
//    follows the moment: pads that swapped places keep their banks on the
//    cue the DJ put in them;
// 3. a hot cue: the row its slot had, when exactly one row held that slot
//    and the moment it held is gone (the pad set again);
// 4. a memory cue named in `moved` (rekordbox::MovedCue): the row at the
//    place it moved from, one with the move's loop flag first;
// 5. the memory cues left, old and new, paired in order of position when
//    there are as many of each, each pair only when under `toleranceUsec`
//    apart.
// Only kind, loop and place pair cues; a colour never decides it.
std::vector<std::optional<size_t>> rowsKept(const std::vector<StoredCueRow> &before,
                                            const std::vector<StoredCueRow> &written,
                                            const std::vector<rekordbox::MovedCue> &moved, int64_t toleranceUsec)
{
    std::vector<std::optional<size_t>> kept(written.size());
    std::vector<bool> taken(before.size(), false);
    const auto apart = [](int64_t a, int64_t b) { return a > b ? a - b : b - a; };
    // The pairs `fits` allows, nearest first (a loop to a loop before a
    // loop to a cue), each cue and row once.
    const auto pairNearest = [&](const std::function<bool(const StoredCueRow &, const StoredCueRow &)> &fits) {
        std::vector<std::tuple<bool, int64_t, size_t, size_t>> pairs;  // loop differs, distance, i, j
        for (size_t i = 0; i < written.size(); ++i) {
            if (kept[i]) {
                continue;
            }
            for (size_t j = 0; j < before.size(); ++j) {
                const int64_t d = apart(written[i].inUsec, before[j].inUsec);
                if (!taken[j] && d < SameMomentUsec && fits(written[i], before[j])) {
                    pairs.emplace_back(written[i].isLoop != before[j].isLoop, d, i, j);
                }
            }
        }
        std::sort(pairs.begin(), pairs.end());
        for (const auto &[loopDiffers, d, i, j] : pairs) {
            if (!kept[i] && !taken[j]) {
                kept[i] = j;
                taken[j] = true;
            }
        }
    };
    // 1.
    pairNearest([](const StoredCueRow &w, const StoredCueRow &b) { return w.kind == b.kind; });
    // 2.
    pairNearest([](const StoredCueRow &w, const StoredCueRow &b) { return w.kind != 0 && b.kind != 0; });
    // 3.
    for (size_t i = 0; i < written.size(); ++i) {
        if (kept[i] || written[i].kind == 0) {
            continue;
        }
        std::optional<size_t> slot;
        size_t inSlot = 0;
        for (size_t j = 0; j < before.size(); ++j) {
            if (before[j].kind == written[i].kind) {
                slot = j;
                ++inSlot;
            }
        }
        if (inSlot == 1 && !taken[*slot]) {
            kept[i] = slot;
            taken[*slot] = true;
        }
    }
    // 4.
    for (const rekordbox::MovedCue &move : moved) {
        if (move.hot) {
            continue;
        }
        const int64_t from = static_cast<int64_t>(move.fromMs) * 1000;
        const int64_t to = static_cast<int64_t>(move.toMs) * 1000;
        std::optional<size_t> cue;
        for (size_t i = 0; i < written.size() && !cue; ++i) {
            if (!kept[i] && written[i].kind == 0 && written[i].isLoop == move.isLoop
                && apart(written[i].inUsec, to) < SameMomentUsec) {
                cue = i;
            }
        }
        // The row at the place it moved from, a loop for a loop and a cue
        // for a cue before the nearest: a memory cue and a memory loop at
        // one place keep their own rows.
        std::optional<size_t> row;
        const auto better = [&](size_t j, size_t than) {
            const bool sameFlag = before[j].isLoop == move.isLoop;
            const bool thanSameFlag = before[than].isLoop == move.isLoop;
            if (sameFlag != thanSameFlag) {
                return sameFlag;
            }
            return apart(before[j].inUsec, from) < apart(before[than].inUsec, from);
        };
        for (size_t j = 0; cue && j < before.size(); ++j) {
            if (!taken[j] && before[j].kind == 0 && apart(before[j].inUsec, from) < SameMomentUsec
                && (!row || better(j, *row))) {
                row = j;
            }
        }
        if (cue && row) {
            kept[*cue] = row;
            taken[*row] = true;
        }
    }
    // 5.
    std::vector<std::pair<int64_t, size_t>> oldFree;  // position, index into before
    std::vector<std::pair<int64_t, size_t>> newFree;  // position, index into written
    for (size_t j = 0; j < before.size(); ++j) {
        if (before[j].kind == 0 && !taken[j]) {
            oldFree.emplace_back(before[j].inUsec, j);
        }
    }
    for (size_t i = 0; i < written.size(); ++i) {
        if (written[i].kind == 0 && !kept[i]) {
            newFree.emplace_back(written[i].inUsec, i);
        }
    }
    if (oldFree.size() == newFree.size()) {
        std::stable_sort(oldFree.begin(), oldFree.end());
        std::stable_sort(newFree.begin(), newFree.end());
        for (size_t k = 0; k < newFree.size(); ++k) {
            if (apart(oldFree[k].first, newFree[k].first) < toleranceUsec) {
                kept[newFree[k].second] = oldFree[k].second;
            }
        }
    }
    return kept;
}

// A new row's cue_id is above every cue_id the cue table and the
// bank lists name: a bank link left naming a cue that is gone (an
// orphan) then never takes in a new cue the DJ did not put there.
int64_t cueIdForNewRow(const SqlCipherDb &db)
{
    SqlCipherStatement highest(db, "SELECT max(ifnull((SELECT max(cue_id) FROM cue), 0), "
                                   "ifnull((SELECT max(cue_id) FROM hotCueBankList_cue), 0))");
    highest.step();
    return highest.columnInt64(0) + 1;
}

// The columns of the cue table that place a cue other than inUsec and
// outUsec: the frame and block positions (in150FramePerSec,
// inMpegFrameNumber, ... and their out* twins) and the beat loop length
// (beatLoopNumerator, beatLoopDenominator), as this table names them; the
// table differs between versions. Seabass computes none of them: a new
// row has them NULL (or the column's default, where it is NOT NULL), and a
// row whose place changed is given the same (#452), so none says a place
// the row no longer has. Names are compared in any letters: the real
// table spells one OutFileOffsetInBlock beside outNumberOfSampleInBlock.
// As the tail of an UPDATE's SET list (", a = NULL, b = NULL"), empty when
// the table has none of them: for every writer that moves a cue row.
std::string placeColumnResetsSql(const SqlCipherDb &db)
{
    const auto startsWith = [](const std::string &name, const std::string &prefix) {
        if (name.size() <= prefix.size()) {
            return false;
        }
        for (size_t k = 0; k < prefix.size(); ++k) {
            if (std::tolower(static_cast<unsigned char>(name[k])) != std::tolower(static_cast<unsigned char>(prefix[k]))) {
                return false;
            }
        }
        return std::isupper(static_cast<unsigned char>(name[prefix.size()]))
            || std::isdigit(static_cast<unsigned char>(name[prefix.size()]));
    };
    std::string resets;
    SqlCipherStatement info(db, "PRAGMA table_info(cue)");
    while (info.step()) {
        const std::string name = info.columnText(1);
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lower == "inusec" || lower == "outusec") {
            continue;
        }
        if (!startsWith(name, "in") && !startsWith(name, "out") && !startsWith(name, "beatLoop")) {
            continue;
        }
        std::string quoted = "\"";
        for (char c : name) {
            quoted += c == '"' ? std::string("\"\"") : std::string(1, c);
        }
        quoted += "\"";
        const bool notNull = info.columnInt64(3) != 0;
        if (!notNull) {
            resets += ", " + quoted + " = NULL";
        } else if (!info.columnIsNull(4)) {
            // What an INSERT naming no value for it would have given.
            resets += ", " + quoted + " = " + info.columnText(4);
        }
    }
    return resets;
}

}  // namespace

namespace
{

constexpr const char *CueTableColumns = "SELECT content_id, cue_id, kind, inUsec, outUsec, isActiveLoop FROM cue";

domain::CueTableEntry cueTableEntry(SqlCipherStatement &select)
{
    domain::CueTableEntry entry;
    entry.cueId = select.columnInt64(1);
    entry.kind = select.columnInt64(2);
    if (entry.understood()) {
        CuePoint &cue = entry.cue;
        cue.kind = entry.kind == 0 ? CuePoint::Kind::Memory : CuePoint::Kind::Hot;
        cue.hotCueNumber = static_cast<int>(entry.kind);
        cue.positionMs = static_cast<double>(select.columnInt64(3)) / 1000.0;
        const int64_t out = select.columnInt64(4);
        cue.isLoop = (!select.columnIsNull(5) && select.columnInt64(5) != 0) || out > select.columnInt64(3);
        cue.loopEndMs = cue.isLoop ? static_cast<double>(out) / 1000.0 : 0.0;
        domain::clampLoopEndToStart(cue);
    }
    return entry;
}

}  // namespace

std::vector<domain::CueTableEntry> readCueTable(const SqlCipherDb &db, int64_t contentId)
{
    std::vector<domain::CueTableEntry> entries;
    SqlCipherStatement select(db, std::string(CueTableColumns) + " WHERE content_id = ? ORDER BY cue_id");
    select.bindInt64(1, contentId);
    while (select.step()) {
        entries.push_back(cueTableEntry(select));
    }
    return entries;
}

OneLibraryCueTables::OneLibraryCueTables(const std::string &pioneerRoot)
{
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, read.pathUtf8(), /*readOnly=*/true);
    db.exec(oneLibraryKeyPragma(read.pathUtf8()));
    SqlCipherStatement select(db, std::string(CueTableColumns) + " ORDER BY content_id, cue_id");
    while (select.step()) {
        m_tables[select.columnInt64(0)].push_back(cueTableEntry(select));
    }
}

const std::vector<domain::CueTableEntry> &OneLibraryCueTables::of(int64_t contentId) const
{
    static const std::vector<domain::CueTableEntry> none;
    const auto found = m_tables.find(contentId);
    return found == m_tables.end() ? none : found->second;
}

std::string OneLibraryCueWriter::dbPathFor(const std::string &pioneerRoot)
{
    // lexically_normal(): one spelling per platform, whatever separators
    // the root arrived with (see exportPdbOf in playlist_edit_changes.cpp).
    return pathToUtf8((pathFromUtf8(pioneerRoot) / "rekordbox" / "exportLibrary.db").lexically_normal());
}

bool OneLibraryCueWriter::existsFor(const std::string &pioneerRoot)
{
    const Looked looked = lookAt(pathFromUtf8(dbPathFor(pioneerRoot)));
    return looked.cannotTell() || looked.isFile();
}

OneLibraryCueWriter::OneLibraryCueWriter(std::string pioneerRoot, std::optional<std::string> realStickRoot)
    : m_pioneerRoot(std::move(pioneerRoot))
{
    // The analysis files are the stick's own, whichever copy of the
    // database this writer was pointed at: pioneerRoot itself when it sits
    // on the stick (whatever the folder is called), the stick's PIONEER
    // folder when the database is a copy somewhere else.
    m_anlzRoot = m_pioneerRoot;
    const auto folder = [](const std::string &path) {
        fs::path normal = pathFromUtf8(path).lexically_normal();
        return normal.has_filename() ? normal : normal.parent_path();  // "/stick/" names "/stick"
    };
    if (realStickRoot && folder(m_pioneerRoot).parent_path() != folder(*realStickRoot)) {
        m_anlzRoot = pathToUtf8(pathFromUtf8(*realStickRoot) / "PIONEER");
    }
    m_stickRoot = realStickRoot ? std::move(*realStickRoot) : pathToUtf8(pathFromUtf8(m_pioneerRoot).parent_path());
    m_dbPath = dbPathFor(m_pioneerRoot);
    m_dbFile = pathFromUtf8(m_dbPath);
    std::error_code ec;
    m_originalFileSize = fs::file_size(m_dbFile, ec);
    if (!ec) {
        m_originalMtime = seabass::infrastructure::lastWriteTime(m_dbFile, ec);
    }
    if (ec) {
        throw std::runtime_error(ec == std::errc::no_such_file_or_directory
                                     ? "onelibrary: " + m_dbPath + " does not exist"
                                     : "onelibrary: " + m_dbPath + " could not be read (" + ec.message() + ")");
    }
    m_originalChecksum = computeChecksum();
}

OneLibraryCueWriter::OneLibraryCueWriter(LookOnly, std::string pioneerRoot)
    : m_pioneerRoot(std::move(pioneerRoot))
{
    m_anlzRoot = m_pioneerRoot;
    m_stickRoot = pathToUtf8(pathFromUtf8(m_pioneerRoot).parent_path());
    m_dbPath = dbPathFor(m_pioneerRoot);
    m_dbFile = pathFromUtf8(m_dbPath);
    m_lookRead = std::make_unique<StickDatabaseRead>(oneLibraryDatabaseRead(m_pioneerRoot));
}

std::unique_ptr<OneLibraryCueWriter> OneLibraryCueWriter::lookingAt(const std::string &pioneerRoot)
{
    return std::unique_ptr<OneLibraryCueWriter>(new OneLibraryCueWriter(LookOnly{}, pioneerRoot));
}

SqlCipherDb &OneLibraryCueWriter::askConnection()
{
    if (!m_lookRead) {
        return writeConnection();
    }
    if (!m_lib) {
        m_lib = std::make_unique<SqlCipherLibrary>();
    }
    if (!m_lookDb) {
        m_lookDb = std::make_unique<SqlCipherDb>(*m_lib, m_lookRead->pathUtf8(), /*readOnly=*/true);
        m_lookDb->exec(oneLibraryKeyPragma(m_lookRead->pathUtf8()));
    }
    return *m_lookDb;
}

std::uint32_t OneLibraryCueWriter::computeChecksum() const
{
    std::ifstream in(m_dbFile, std::ios::binary);
    if (!in) {
        throw std::runtime_error("onelibrary: " + m_dbPath + " could not be opened to checksum it");
    }
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(m_dbFile, ec);
    if (ec) {
        throw std::runtime_error("onelibrary: " + m_dbPath + " has no size to checksum it by (" + ec.message() + ")");
    }
    // Counted against the size: a read that stops early looks like the end
    // of the file to the stream, and the checksum of part of the database
    // would pass for the database's (#296).
    const auto &stopsAt = infrastructure::readStopsAtForTesting();
    const std::optional<std::size_t> stop = stopsAt ? stopsAt(m_dbPath) : std::nullopt;
    unsigned long crc = crc32(0L, Z_NULL, 0);
    std::uintmax_t came = 0;
    std::array<char, 65536> buffer;
    while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0) {
        std::uintmax_t got = static_cast<std::uintmax_t>(in.gcount());
        if (stop && came + got > *stop) {
            got = *stop > came ? *stop - came : 0;
        }
        crc = crc32(crc, reinterpret_cast<const Bytef *>(buffer.data()), static_cast<uInt>(got));
        came += got;
        if (stop && came >= *stop) {
            break;
        }
    }
    if (came != size) {
        throw std::runtime_error("onelibrary: " + m_dbPath + " could not be read whole to checksum it: "
                                 + std::to_string(came) + " of its " + std::to_string(size) + " bytes came");
    }
    return static_cast<std::uint32_t>(crc);
}

void OneLibraryCueWriter::checkNotStale() const
{
    std::error_code statEc;
    auto currentSize = fs::file_size(m_dbFile, statEc);
    auto currentMtime = seabass::infrastructure::lastWriteTime(m_dbFile, statEc);
    bool statMismatch = statEc || currentSize != m_originalFileSize || currentMtime != m_originalMtime;
    bool checksumMismatch = computeChecksum() != m_originalChecksum;
    if (statMismatch || checksumMismatch) {
        throw std::runtime_error("onelibrary: " + m_dbPath +
                                  " changed since this writer was opened, refusing to write a stale copy");
    }
}

void OneLibraryCueWriter::refreshStalenessBaseline()
{
    std::error_code refreshEc;
    m_originalFileSize = fs::file_size(m_dbFile, refreshEc);
    m_originalMtime = seabass::infrastructure::lastWriteTime(m_dbFile, refreshEc);
    m_originalChecksum = computeChecksum();
}

SqlCipherDb &OneLibraryCueWriter::writeConnection()
{
    if (m_finished) {
        // Reopening here would recreate the -wal and -shm finishWriting()
        // just removed, and the baseline this writer holds no longer
        // describes the file, so the next write would fail with a
        // staleness error that blames the wrong thing.
        throw std::runtime_error("onelibrary: this writer has finished for the save; a new one is needed to write again");
    }
    if (m_lookRead) {
        // Opening the stick's own file would make its -wal and -shm, and
        // fold a leftover -wal into it (#444).
        throw std::runtime_error("onelibrary: this writer only looks at a copy of " + m_dbPath);
    }
    if (!m_lib) {
        m_lib = std::make_unique<SqlCipherLibrary>();
    }
    if (!m_writeDb) {
        auto db = std::make_unique<SqlCipherDb>(*m_lib, m_dbPath, /*readOnly=*/false);
        db->exec(oneLibraryKeyPragma(m_dbPath));
        leaveLogAloneOn(*db);
        m_writeDb = std::move(db);
    }
    return *m_writeDb;
}

SqlCipherDb &OneLibraryCueWriter::verifyConnection()
{
    if (m_finished) {
        // Read-only or not, opening a WAL database recreates the -shm and
        // -wal that finishWriting() just removed.
        throw std::runtime_error("onelibrary: this writer has finished for the save; a new one is needed to read back");
    }
    if (m_lookRead) {
        throw std::runtime_error("onelibrary: this writer only looks at a copy of " + m_dbPath);
    }
    if (!m_lib) {
        m_lib = std::make_unique<SqlCipherLibrary>();
    }
    if (!m_verifyDb) {
        auto db = std::make_unique<SqlCipherDb>(*m_lib, m_dbPath, /*readOnly=*/true);
        db->exec(oneLibraryKeyPragma(m_dbPath));
        leaveLogAloneOn(*db);
        m_verifyDb = std::move(db);
    }
    return *m_verifyDb;
}

namespace
{

// Whether a SQLite result code means a read-back could not be MADE: the
// connection was busy or locked past its wait, could not open the file,
// or hit an I/O error reading it. Only these are "written, could not be
// checked" (#161). Anything else -- SQLITE_CORRUPT, SQLITE_NOTADB, ...
// -- seen right after our own committed write means the database is
// damaged, which is a FAILED check and takes the existing rollback
// path, as before #161. Extended codes keep the primary code in their
// low byte, so masking covers them.
bool isReadBackNotMadeCode(int code)
{
    switch (code & 0xff) {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
    case SQLITE_CANTOPEN:
    case SQLITE_IOERR:
        return true;
    default:
        return false;
    }
}

// The read-back outcome of a failed SQLite call: OneLibraryReadBackNotMade
// when the code says the check could not be made, the SqlCipherError
// itself (a failed check) otherwise.
[[noreturn]] void throwReadBackOutcome(const SqlCipherError &e)
{
    if (isReadBackNotMadeCode(e.code())) {
        throw OneLibraryReadBackNotMade(std::string("onelibrary: the read-back could not be made: ") + e.what());
    }
    throw;
}

}  // namespace

SqlCipherDb &OneLibraryCueWriter::readBackConnection()
{
    // A read-back runs after the write committed, so a check that could
    // not be made (busy, locked, cannot open, I/O) is not a failed write
    // (#161) -- but a database that opens and then does not read as one
    // right after our own write is damaged: that is a failed check and
    // is thrown on, so the save rolls back as it did before #161.
    try {
        if (m_readBackHook) {
            m_readBackHook();
        }
        return verifyConnection();
    } catch (const SqlCipherError &e) {
        throwReadBackOutcome(e);
    } catch (const std::exception &e) {
        throw OneLibraryReadBackNotMade(std::string("onelibrary: the read-back could not be made: ") + e.what());
    }
}

void OneLibraryCueWriter::noteBankLinkDropped(const std::string &detail)
{
    m_droppedBankLinks.push_back(detail);
    if (m_bankLinkDroppedHandler) {
        m_bankLinkDroppedHandler(detail);
    }
}

void OneLibraryCueWriter::noteUnmadeReadBack(const std::string &detail)
{
    m_unmadeReadBacks.push_back(detail);
    if (m_unmadeReadBackHandler) {
        m_unmadeReadBackHandler(detail);
    }
}

namespace
{

// A statement on the read-back connection, for a read-back after a
// committed write. Only a way the read can fail to be MADE -- BUSY,
// LOCKED, CANTOPEN, IOERR on prepare, step() or run(): a lock held past
// the read's wait, a file that cannot be opened -- throws
// OneLibraryReadBackNotMade, because the write had already committed and
// this is "written, could not be checked", not a failed write (#161).
// Any other SQLite error (CORRUPT, NOTADB, ...) right after our own
// write means the database is damaged: a failed check, thrown on as the
// SqlCipherError so the save rolls back as before #161. What the read
// finds when it runs is the caller's to judge; a mismatch still throws
// the caller's own std::runtime_error, untouched.
class ReadBackStatement
{
public:
    ReadBackStatement(SqlCipherDb &db, const std::string &sql)
    {
        try {
            m_stmt = std::make_unique<SqlCipherStatement>(db, sql);
        } catch (const SqlCipherError &e) {
            throwReadBackOutcome(e);
        } catch (const std::exception &e) {
            throw OneLibraryReadBackNotMade(std::string("onelibrary: the read-back could not be made: ") + e.what());
        }
    }
    void bindInt64(int index, int64_t value) { m_stmt->bindInt64(index, value); }
    void bindText(int index, const std::string &value) { m_stmt->bindText(index, value); }
    void bindNull(int index) { m_stmt->bindNull(index); }
    void run()
    {
        try {
            m_stmt->run();
        } catch (const SqlCipherError &e) {
            throwReadBackOutcome(e);
        } catch (const std::exception &e) {
            throw OneLibraryReadBackNotMade(std::string("onelibrary: the read-back could not be made: ") + e.what());
        }
    }
    bool step()
    {
        try {
            return m_stmt->step();
        } catch (const SqlCipherError &e) {
            throwReadBackOutcome(e);
        } catch (const std::exception &e) {
            throw OneLibraryReadBackNotMade(std::string("onelibrary: the read-back could not be made: ") + e.what());
        }
    }
    int64_t columnInt64(int index) { return m_stmt->columnInt64(index); }
    std::string columnText(int index) { return m_stmt->columnText(index); }
    bool columnIsNull(int index) { return m_stmt->columnIsNull(index); }

private:
    std::unique_ptr<SqlCipherStatement> m_stmt;
};

}  // namespace

void OneLibraryCueWriter::writeCuesForPath(const std::string &filePath, const std::vector<CuePoint> &requested,
                                           const std::vector<rekordbox::MovedCue> &moved)
{
    // Staleness guard, adapted from PdbRowWriter's own convention to
    // this format: PdbRowWriter reads a whole file into memory once and
    // must re-check nothing else wrote it before a later blind
    // overwrite; here the write goes through a real SQL transaction
    // (SQLite's own file locking already prevents two writers from
    // racing *during* it), so the equivalent check is "does the file on
    // disk still look like the one this writer was constructed
    // against", refusing if something rewrote it out from under us in
    // between construction and this call.
    checkNotStale();

    std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();
    // Every row listing this file gets the same cues; see contentIdsOfFile().
    writeCuesForRows(db, contentPath, contentIdsOfFile(db, contentPath), requested, moved);
}

namespace
{

// The row `contentId` alone, or OneLibraryRowMissing.
std::vector<int64_t> theRow(SqlCipherDb &db, int64_t contentId)
{
    SqlCipherStatement find(db, "SELECT 1 FROM content WHERE content_id = ?");
    find.bindInt64(1, contentId);
    if (!find.step()) {
        throw OneLibraryRowMissing("onelibrary: no content row with content_id " + std::to_string(contentId));
    }
    return {contentId};
}

}  // namespace

void OneLibraryCueWriter::writeCuesForContents(const std::vector<int64_t> &contentIds, const std::vector<CuePoint> &requested,
                                               const std::vector<rekordbox::MovedCue> &moved)
{
    // The staleness guard of writeCuesForPath().
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::string what;
    const std::vector<int64_t> rows = rowsOfOneAnalysis(db, contentIds, what);
    if (!rows.empty()) {
        writeCuesForRows(db, what, rows, requested, moved);
    }
}

void OneLibraryCueWriter::writeHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad,
                                                    const std::optional<CuePoint> &cue, bool moves,
                                                    const domain::CueLabel &label)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::string what;
    const std::vector<int64_t> rows = rowsOfOneAnalysis(db, contentIds, what);
    if (rows.empty()) {
        return;
    }
    writeFilesThenTable(
        db, what, rows,
        [&](rekordbox::RekordboxCueWriter &writer, const std::string &analysisFile,
            const rekordbox::RekordboxCueWriter::BeforeWrite &beforeWrite) {
            writer.writeHotCuePad(analysisFile, pad, cue, moves, label, beforeWrite);
        },
        [&] { writePadRows(db, rows, pad, cue, moves, label); });
}

void OneLibraryCueWriter::labelHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad,
                                                    const domain::CueLabel &label)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::string what;
    const std::vector<int64_t> rows = rowsOfOneAnalysis(db, contentIds, what);
    if (rows.empty() || !label.any()) {
        return;
    }
    writeFilesThenTable(
        db, what, rows,
        [&](rekordbox::RekordboxCueWriter &writer, const std::string &analysisFile,
            const rekordbox::RekordboxCueWriter::BeforeWrite &beforeWrite) {
            writer.labelHotCuePad(analysisFile, pad, label, beforeWrite);
        },
        [&] { labelPadRows(db, rows, pad, label); });
}

void OneLibraryCueWriter::splitHotCuePadForContents(const std::vector<int64_t> &contentIds, int pad,
                                                    rekordbox::RekordboxCueWriter::PadSplit split, int toPad)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::string what;
    const std::vector<int64_t> rows = rowsOfOneAnalysis(db, contentIds, what);
    if (rows.empty()) {
        return;
    }
    writeFilesThenTable(
        db, what, rows,
        [&](rekordbox::RekordboxCueWriter &writer, const std::string &analysisFile,
            const rekordbox::RekordboxCueWriter::BeforeWrite &beforeWrite) {
            writer.splitHotCuePad(analysisFile, pad, split, toPad, beforeWrite);
        },
        [&] { splitPadRows(db, rows, pad, split, toPad); });
}

std::vector<int64_t> OneLibraryCueWriter::rowsOfOneAnalysis(SqlCipherDb &db, const std::vector<int64_t> &contentIds,
                                                            std::string &what)
{
    std::vector<int64_t> rows;
    what = "content_id";
    const bool hasColumn = hasAnalysisPathColumn(db);
    std::optional<std::string> analysisKey;
    for (const int64_t contentId : contentIds) {
        if (std::find(rows.begin(), rows.end(), contentId) == rows.end()) {
            theRow(db, contentId);
            // One list for rows naming one analysis file: the same list
            // over two rows' different files would put one row's cues over
            // the cues only the other holds. Refused before anything is
            // written.
            const std::vector<std::string> named = analysisFilesOf(db, {contentId}, hasColumn);
            const std::string key = named.empty() ? std::string() : application::normalizedPathKey(named.front());
            if (analysisKey && *analysisKey != key) {
                throw std::invalid_argument("onelibrary: content_id " + std::to_string(rows.front()) + " and "
                                            + std::to_string(contentId)
                                            + " name different analysis files; one cue list is not written over both");
            }
            analysisKey = key;
            rows.push_back(contentId);
            what += " " + std::to_string(contentId);
        }
    }
    return rows;
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsSharingFiles(const std::string &filePath,
                                                                 const std::vector<std::string> &written,
                                                                 std::vector<int64_t> *ofTheirOwn)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::set<std::string> writtenKeys;
    for (const std::string &file : written) {
        writtenKeys.insert(application::normalizedPathKey(file));
    }
    // Whether the row's analysis files on the stick are all among those
    // just written; nothing when it names none on the stick, which is not
    // the same: such a row shares none, and what it holds is not known to
    // be wrong.
    const auto sharesWritten = [&](int64_t contentId) -> std::optional<bool> {
        const std::vector<std::string> files = cueFilesOfRows(db, {contentId});
        if (files.empty()) {
            return std::nullopt;
        }
        return std::all_of(files.begin(), files.end(), [&writtenKeys](const std::string &file) {
            return writtenKeys.count(application::normalizedPathKey(file)) > 0;
        });
    };
    // Found by the analysis file each row names, whatever its stored path
    // says: the file just written is what the players read, and a row
    // naming it is one cue list with the row written, which is the rule
    // Align Cue Points hides such a row from its list by. Looked up by
    // path, a row of another spelling was missed (an exact spelling hides
    // the folded ones, two folded spellings answer "no row") and kept
    // its old cues in its table, listed nowhere and written by nothing.
    // The .EXT or the .DAT the row names, built from its name alone, picks
    // the candidates before any file is looked at; the folder the files just
    // written are in picks the rows worth building it for
    // (likeAnyPathWithPart()). That folder is a part of the row's own
    // path only when it lies below the analysis root, which the row's
    // path is joined to; otherwise every row is a candidate.
    std::vector<int64_t> sharing;
    if (!writtenKeys.empty() && hasAnalysisPathColumn(db)) {
        const std::string rootKey = application::normalizedPathKey(m_anlzRoot) + "/";
        std::set<std::string> patterns;
        bool everyRow = false;
        for (const std::string &key : writtenKeys) {
            const bool below = key.compare(0, rootKey.size(), rootKey) == 0
                && key.find('/', rootKey.size()) != std::string::npos;  // path-ok: a file path key below the analysis root
            const std::optional<std::string> pattern = below ? likeAnyPathWithPart(parentPartOf(key)) : std::nullopt;
            everyRow = everyRow || !pattern;
            if (pattern) {
                patterns.insert(*pattern);
            }
        }
        if (everyRow) {
            patterns = {"%"};
        }
        std::set<int64_t> candidates;
        for (const std::string &pattern : patterns) {
            SqlCipherStatement scan(db, "SELECT content_id, analysisDataFilePath FROM content WHERE "
                                            + std::string(AnalysisPathLike) + " AND analysisDataFilePath <> ''");
            scan.bindText(1, pattern);
            while (scan.step()) {
                const std::string named = scan.columnText(1);
                if (writtenKeys.count(application::normalizedPathKey(rekordbox::extAnlzPath(m_anlzRoot, named))) > 0
                    || writtenKeys.count(application::normalizedPathKey(rekordbox::datAnlzPath(m_anlzRoot, named))) > 0) {
                    candidates.insert(scan.columnInt64(0));
                }
            }
        }
        for (const int64_t contentId : candidates) {
            if (sharesWritten(contentId).value_or(false)) {
                sharing.push_back(contentId);
            }
        }
    }
    if (!ofTheirOwn) {
        return sharing;
    }
    // The rows of the audio file naming files of their own: by its path,
    // since that is what they have in common with the row written, in
    // every spelling the key folds, as contentIdsWithAnalysisOf() finds a
    // row's siblings. Through contentIdsAt() an exact spelling hid a row
    // of its own in capitals, and Sync wrote where it could not tell.
    for (const int64_t contentId :
         contentIdsWithPathKey(db, application::normalizedPathKey(toContentPath(m_stickRoot, filePath)))) {
        if (std::find(sharing.begin(), sharing.end(), contentId) == sharing.end()
            && sharesWritten(contentId) == std::optional<bool>(false)) {
            ofTheirOwn->push_back(contentId);
        }
    }
    return sharing;
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsWithAnalysisOf(int64_t contentId, std::vector<int64_t> *namingOther)
{
    checkNotStale();
    if (namingOther) {
        namingOther->clear();
    }
    std::vector<int64_t> rows{contentId};
    std::vector<int64_t> other;
    try {
        SqlCipherDb &db = writeConnection();
        if (!hasAnalysisPathColumn(db)) {
            return rows;
        }
        std::string path;
        std::string analysis;
        {
            SqlCipherStatement own(db, "SELECT path, analysisDataFilePath FROM content WHERE content_id = ?");
            own.bindInt64(1, contentId);
            if (!own.step()) {
                return rows;
            }
            path = own.columnIsNull(0) ? std::string() : own.columnText(0);
            analysis = own.columnIsNull(1) ? std::string() : own.columnText(1);
        }
        const std::string pathKey = application::normalizedPathKey(path);
        if (pathKey.empty()) {
            return rows;
        }
        const std::string analysisKey = application::normalizedPathKey(analysis);
        // The row's own stored path, spelt as the page compares paths
        // (normalizedPathKey: FAT32 and exFAT do not tell case apart), so
        // the save writes the rows the page listed as one. Only the rows
        // whose path has the file's name in it can be of the file, so
        // only they are keyed (likeAnyPathWithPart()); a name LIKE cannot
        // fold has every row keyed.
        const std::string pattern = likeAnyPathWithPart(lastPartOf(pathKey)).value_or("%");
        SqlCipherStatement scan(db, "SELECT content_id, path, analysisDataFilePath FROM content WHERE "
                                        + std::string(PathLike) + " ORDER BY content_id");
        scan.bindText(1, pattern);
        while (scan.step()) {
            const int64_t id = scan.columnInt64(0);
            if (id == contentId || application::normalizedPathKey(scan.columnText(1)) != pathKey) {
                continue;
            }
            const std::string key =
                scan.columnIsNull(2) ? std::string() : application::normalizedPathKey(scan.columnText(2));
            if (!analysisKey.empty() && key == analysisKey) {
                rows.push_back(id);
            } else if (!key.empty()) {
                other.push_back(id);
            }
        }
    } catch (const std::exception &e) {
        // The rows beside it could not be looked up, so which rows share
        // its analysis file is not known.
        throw OneLibraryRowsUnknown("onelibrary: the rows sharing content_id " + std::to_string(contentId)
                                    + "'s analysis file could not be looked up: " + e.what());
    }
    if (namingOther) {
        *namingOther = std::move(other);
    }
    return rows;
}

void OneLibraryCueWriter::writeCuesForRows(SqlCipherDb &db, const std::string &what, const std::vector<int64_t> &contentIds,
                                           const std::vector<CuePoint> &requested,
                                           const std::vector<rekordbox::MovedCue> &moved)
{
    // A cue before the start of the track, at a time that is not a
    // number, or past what the analysis files hold, is left out and the
    // rest written, as the analysis files below leave it out: the table
    // holds a time as a whole count of microseconds, and such a cue has
    // none. This call has no result to say so in: the caller's save log
    // does (rekordbox::cuesWithNoPlace(), recordCuesLeftOut()).
    const std::vector<CuePoint> cues = rekordbox::writableCues(requested);
    writeFilesThenTable(
        db, what, contentIds,
        [&](rekordbox::RekordboxCueWriter &writer, const std::string &analysisFile,
            const rekordbox::RekordboxCueWriter::BeforeWrite &beforeWrite) {
            writer.setWritesCueNames(m_writesCueNames);
            writer.setGivesLostNamesBack(m_givesLostNamesBack);
            writer.setNamesNewCues(m_namesNewCues);
            writer.setKeepsTypedNames(m_keepsTypedNames);
            writer.writeCuesToAnalysisFile(analysisFile, cues, rekordbox::RekordboxCueWriter::Rewrite::OnlyIfChanged,
                                           beforeWrite, moved);
        },
        [&] { writeCueRows(db, contentIds, cues, moved); });
}

void OneLibraryCueWriter::writeFilesThenTable(SqlCipherDb &db, const std::string &what,
                                              const std::vector<int64_t> &contentIds, const WriteCueFile &writeFile,
                                              const std::function<void()> &writeTable)
{
    // The cues a player shows first: the analysis file each row names,
    // through the writer DeviceLibrary's cues go through, with its
    // read-back and its put-back on failure. Before the table, and put
    // back if the table then fails, so the call lands whole or not at all
    // for a caller that has no backup of its own to restore from.
    //
    // OnlyIfChanged: when DeviceLibrary lists this file it names the same
    // analysis file, and a save mirroring a DeviceLibrary write here finds
    // the cues already in it. Rewriting 167 KB per track to change nothing
    // is what that would otherwise cost on a stick, and it would back the
    // file up for nothing too: the hook runs only for a file that changes.
    std::vector<std::pair<std::string, std::string>> written;  // path, bytes before
    const auto putBack = [&written]() {
        for (const auto &[path, bytes] : written) {
            if (!infrastructure::writeFileDurablyAtomic(path, bytes)) {
                std::cerr << "warning: onelibrary: " << path
                          << " could NOT be put back after a failed cue write and needs restoring from the backup\n";
            }
        }
    };
    try {
        rekordbox::RekordboxCueWriter fileWriter(m_anlzRoot);
        for (const std::string &analysisFile : analysisFilesOf(db, contentIds, hasAnalysisPathColumn(db))) {
            const std::string ext = rekordbox::extAnlzPath(m_anlzRoot, analysisFile);
            const Looked looked = lookAt(pathFromUtf8(ext));
            if (looked.cannotTell()) {
                // The players may well read it: the table alone would leave them disagreeing.
                throw std::runtime_error("onelibrary: " + ext + " could not be looked at before writing it: "
                                         + looked.error.message());
            }
            if (!looked.isFile()) {
                // Nothing analysed the track, or the file was lost. The
                // table below is all there is to write, and no player is
                // known to read it, so say so rather than pass in silence.
                std::cerr << "warning: onelibrary: " << what << " names analysis file " << analysisFile
                          << ", which is not on the stick; its cues went into the cue table only\n";
                continue;
            }
            writeFile(
                fileWriter, analysisFile,
                [this, &written](const std::vector<std::string> &files) {
                    for (const std::string &file : files) {
                        if (m_beforeCueFileWrite) {
                            m_beforeCueFileWrite(file);
                        }
                        // The undo record holds the whole file or the write
                        // does not happen: part of it restored would be a
                        // damaged analysis file (#296).
                        std::string why;
                        std::optional<std::string> before = infrastructure::readWholeFile(pathFromUtf8(file), &why);
                        if (!before) {
                            throw std::runtime_error("onelibrary: " + file + " could not be read whole before writing it: "
                                                     + why);
                        }
                        written.push_back({file, std::move(*before)});
                    }
                });
        }
        writeTable();
        // A read-back that cannot be made does not reach here as an
        // exception: the table's write records it and returns normally, and
        // putting the analysis files back beside a committed table write
        // would leave the two disagreeing (#161).
    } catch (...) {
        putBack();
        throw;
    }
}

void OneLibraryCueWriter::writeCueRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds,
                                       const std::vector<CuePoint> &cues, const std::vector<rekordbox::MovedCue> &moved)
{
    // Each cue's slot (kind: 0 for a memory cue, otherwise the hot cue
    // slot number) and position in whole microseconds, as written below.
    std::vector<std::pair<int64_t, int64_t>> slotsAndPositions;
    slotsAndPositions.reserve(cues.size());
    for (const auto &cue : cues) {
        slotsAndPositions.emplace_back(cue.kind == CuePoint::Kind::Hot ? cue.hotCueNumber : 0,
                                       static_cast<int64_t>(cue.positionMs * 1000.0));
    }
    // The colour index each written cue gets in each row. The domain model
    // carries no OneLibrary colour, so a cue keeps the colour of the row it
    // is written over (rowsKept(), below), and a new cue gets 0: never the
    // colour of another cue.
    std::map<int64_t, std::vector<int64_t>> coloursByContentId;
    // Each row's table as it was, by slot and position: told apart below
    // when the rows written as one held different tables.
    std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> tableBefore;
    for (int64_t contentId : contentIds) {
        auto &table = tableBefore[contentId];
        SqlCipherStatement places(db, "SELECT kind, inUsec FROM cue WHERE content_id = ?");
        places.bindInt64(1, contentId);
        while (places.step()) {
            table.emplace_back(places.columnInt64(0), places.columnInt64(1));
        }
        std::sort(table.begin(), table.end());
    }

    // Each row's cues written over in place, keeping their cue_ids and so
    // their hot cue bank links (#452): the cue_id each written cue keeps,
    // if any, and the rows no written cue takes, which go with
    // their bank links. How many bank links each row has, for the
    // read-back and to say which links went.
    struct RowPlan
    {
        std::vector<std::optional<int64_t>> keptCueId;  // per written cue, nothing for a new row
        std::vector<bool> placeChanged;          // per written cue: a kept row's start, end or loop flag changes
        std::vector<std::string> names;          // per written cue
        std::vector<int64_t> droppedCueIds;      // rows no written cue takes
        std::map<int64_t, int64_t> bankLinks;    // cue_id -> links before
        std::map<int64_t, std::string> placeOf;  // dropped cue_id -> "pad B at 1:07.751"
    };
    std::map<int64_t, RowPlan> plans;
    std::vector<StoredCueRow> writtenRows;
    for (const auto &cue : cues) {
        StoredCueRow row;
        row.kind = cue.kind == CuePoint::Kind::Hot ? cue.hotCueNumber : 0;
        row.inUsec = static_cast<int64_t>(cue.positionMs * 1000.0);
        row.isLoop = cue.isLoop;
        row.outUsec = cue.isLoop ? static_cast<int64_t>(cue.loopEndMs * 1000.0) : row.inUsec;
        writtenRows.push_back(row);
    }
    // The tempo is not known here: the tolerance sync uses when it is not.
    const auto toleranceUsec = static_cast<int64_t>(domain::CueFallbackToleranceMs * 1000.0);
    for (int64_t contentId : contentIds) {
        std::vector<StoredCueRow> rows;
        {
            SqlCipherStatement select(db, "SELECT cue_id, kind, inUsec, outUsec, isActiveLoop, colorTableIndex, cueComment FROM cue "
                                          "WHERE content_id = ? ORDER BY cue_id");
            select.bindInt64(1, contentId);
            while (select.step()) {
                StoredCueRow row;
                row.cueId = select.columnInt64(0);
                row.kind = select.columnInt64(1);
                row.inUsec = select.columnInt64(2);
                row.outUsec = select.columnIsNull(3) ? row.inUsec : select.columnInt64(3);
                // A loop as the reader takes one (cueTableEntry()): flagged,
                // or an out after its in.
                row.isLoop = (!select.columnIsNull(4) && select.columnInt64(4) != 0) || row.outUsec > row.inUsec;
                row.colour = select.columnIsNull(5) ? 0 : select.columnInt64(5);
                row.comment = select.columnText(6);
                rows.push_back(row);
            }
        }
        const std::vector<std::optional<size_t>> kept = rowsKept(rows, writtenRows, moved, toleranceUsec);
        RowPlan &plan = plans[contentId];
        std::vector<bool> taken(rows.size(), false);
        for (size_t i = 0; i < kept.size(); ++i) {
            const auto &row = kept[i];
            plan.keptCueId.push_back(row ? std::optional<int64_t>(rows[*row].cueId) : std::nullopt);
            coloursByContentId[contentId].push_back(row ? rows[*row].colour : 0);
            // The end counts for a loop only: a cue point's out is its in,
            // or nothing in a row rekordbox wrote.
            plan.placeChanged.push_back(row
                                        && (rows[*row].inUsec != writtenRows[i].inUsec
                                            || rows[*row].isLoop != writtenRows[i].isLoop
                                            || (writtenRows[i].isLoop && rows[*row].outUsec != writtenRows[i].outUsec)));
            plan.names.push_back(cues[i].comment);
            // This table can name a cue the plan knows without a name, or
            // with another: the plan read the analysis file.
            if (row && m_keepsTypedNames && rows[*row].kind == writtenRows[i].kind
                && rows[*row].isLoop == writtenRows[i].isLoop
                && std::abs(rows[*row].inUsec - writtenRows[i].inUsec) < toleranceUsec
                && (!writtenRows[i].isLoop || std::abs(rows[*row].outUsec - writtenRows[i].outUsec) < toleranceUsec)) {
                CuePoint had = cues[i];
                had.comment = rows[*row].comment;
                plan.names.back() = domain::keptCueName(had, cues[i]);
            }
            if (row) {
                taken[*row] = true;
            }
        }
        for (size_t j = 0; j < rows.size(); ++j) {
            if (!taken[j]) {
                plan.droppedCueIds.push_back(rows[j].cueId);
            }
            SqlCipherStatement links(db, "SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?");
            links.bindInt64(1, rows[j].cueId);
            links.step();
            plan.bankLinks[rows[j].cueId] = links.columnInt64(0);
        }
        for (const domain::CueTableEntry &entry : readCueTable(db, contentId)) {
            if (std::find(plan.droppedCueIds.begin(), plan.droppedCueIds.end(), entry.cueId) != plan.droppedCueIds.end()) {
                plan.placeOf[entry.cueId] = entry.understood() ? domain::describeCuePlaces({entry.cue})
                                                               : "a cue of kind " + std::to_string(entry.kind);
            }
        }
    }

    // The place columns Seabass does not compute, as this table has them:
    // a kept row whose place changes has them reset, as a new row has.
    const std::string resetSql = placeColumnResetsSql(db);

    db.exec("BEGIN IMMEDIATE;");
    try {
        int64_t nextCueId = cueIdForNewRow(db);
        for (int64_t contentId : contentIds) {
            const std::vector<int64_t> &colourOf = coloursByContentId[contentId];
            const RowPlan &plan = plans[contentId];
            for (size_t index = 0; index < cues.size(); ++index) {
                    const CuePoint &cue = cues[index];
                    // kind: 0 for a memory cue, otherwise the hot cue slot
                    // number, matching the DOCUMENTED convention of
                    // master.db's structurally-equivalent djmdCue.Kind
                    // ("0 if memory cue, otherwise the number of Hot Cue").
                    // Device Library Plus's own schema is described by prior
                    // reverse-engineering as "similar to the main Rekordbox
                    // database", and this stick's own OneLibrary cue table
                    // is empty (never populated), so this specific mapping
                    // is a well-reasoned inference, not independently
                    // confirmed against real Device Library Plus data,
                    // see docs/onelibrary-format.md.
                    int kind = cue.kind == CuePoint::Kind::Hot ? cue.hotCueNumber : 0;
                    int64_t inUsec = static_cast<int64_t>(cue.positionMs * 1000.0);
                    // A loop keeps its out point and is flagged as one; a cue
                    // point has out == in, matching export.pdb's convention.
                    const int64_t outUsec = cue.isLoop ? static_cast<int64_t>(cue.loopEndMs * 1000.0) : inUsec;

                    // A cue that keeps its row is written over in place, so
                    // its cue_id and what names it (the hot cue bank lists)
                    // stay; any other is a new row. The same columns either
                    // way, in the same order.
                    // A kept row whose start, end or loop flag changes has
                    // its other place columns reset (placeColumnResetsSql()):
                    // they would say the old place, or the old loop length.
                    const std::optional<int64_t> keptCueId = plan.keptCueId[index];
                    SqlCipherStatement insert(
                        db, keptCueId ? "UPDATE cue SET content_id = ?, kind = ?, colorTableIndex = ?, "
                                        "cueComment = ?, isActiveLoop = ?, inUsec = ?, outUsec = ?"
                                            + (plan.placeChanged[index] ? resetSql : std::string()) + " WHERE cue_id = ?"
                                      : std::string("INSERT INTO cue (content_id, kind, colorTableIndex, cueComment, "
                                                    "isActiveLoop, inUsec, outUsec, cue_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?)"));
                    insert.bindInt64(1, contentId);
                    insert.bindInt64(2, kind);
                    // colorTableIndex: no verified RGB/hex to index mapping
                    // exists anywhere this was cross-checked against (see
                    // docs/onelibrary-format.md), so a cue takes the index
                    // carried over above, and one with nothing to carry
                    // gets 0 (a defined, inert default) rather than a guess.
                    insert.bindInt64(3, colourOf[index]);
                    // Never rekordbox's trailing NUL (#100), whatever the
                    // cue came through.
                    const std::string comment = domain::withoutTrailingNuls(plan.names[index]);
                    if (comment.empty()) {
                        insert.bindNull(4);
                    } else {
                        insert.bindText(4, comment);
                    }
                    insert.bindInt64(5, cue.isLoop ? 1 : 0);
                    insert.bindInt64(6, inUsec);
                    insert.bindInt64(7, outUsec);
                    insert.bindInt64(8, keptCueId ? *keptCueId : nextCueId++);
                    insert.run();
            }
        }
        // The rows no written cue took, after every row's new rows went in:
        // a new row then never takes the cue_id of one going here, which
        // SQLite would hand out again had it gone first, whichever of the
        // rows written as one it belongs to.
        for (int64_t contentId : contentIds) {
            const RowPlan &plan = plans[contentId];
            for (int64_t cueId : plan.droppedCueIds) {
                // The bank links first, while the cue they name is there,
                // as removeCueRows() does: a link to no cue is an orphan.
                SqlCipherStatement delBank(db, "DELETE FROM hotCueBankList_cue WHERE cue_id = ?");
                delBank.bindInt64(1, cueId);
                delBank.run();
                SqlCipherStatement del(db, "DELETE FROM cue WHERE cue_id = ? AND content_id = ?");
                del.bindInt64(1, cueId);
                del.bindInt64(2, contentId);
                del.run();
            }
        }
        db.exec("COMMIT;");
    } catch (...) {
        // Best-effort: never let a rollback failure mask (or replace,
        // via a second throw) the original error that triggered it.
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Correctness verification: SQLite's transaction already guarantees
    // the commit was durable, but not that this code wrote what it
    // meant to, re-open fresh and read the rows back, mirroring
    // PdbRowWriter::commit()'s "re-parse the edited result before
    // trusting it" check, adapted to "re-read the committed result
    // before trusting it" for a SQL store.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (int64_t contentId : contentIds) {
            ReadBackStatement row(verifyDb, "SELECT count(*) FROM content WHERE content_id = ?");
            row.bindInt64(1, contentId);
            row.step();
            if (row.columnInt64(0) != 1) {
                throw std::runtime_error("onelibrary: post-write verification failed, content row vanished");
            }
            ReadBackStatement verify(verifyDb, "SELECT count(*) FROM cue WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            auto actualCount = static_cast<size_t>(verify.columnInt64(0));
            if (actualCount != cues.size()) {
                throw std::runtime_error("onelibrary: post-write verification failed, expected " +
                                          std::to_string(cues.size()) + " cue row(s), found " +
                                          std::to_string(actualCount));
            }
            // Every cue written over in place is still this row's, at the
            // place written, with the bank links it had (#452); every row
            // that went took its links with it.
            const RowPlan &plan = plans[contentId];
            for (size_t index = 0; index < cues.size(); ++index) {
                if (!plan.keptCueId[index]) {
                    continue;
                }
                const int64_t cueId = *plan.keptCueId[index];
                ReadBackStatement kept(verifyDb, "SELECT (SELECT count(*) FROM cue WHERE cue_id = ? AND content_id = ? "
                                                 "AND kind = ? AND inUsec = ?), "
                                                 "(SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?)");
                kept.bindInt64(1, cueId);
                kept.bindInt64(2, contentId);
                kept.bindInt64(3, slotsAndPositions[index].first);
                kept.bindInt64(4, slotsAndPositions[index].second);
                kept.bindInt64(5, cueId);
                kept.step();
                if (kept.columnInt64(0) != 1) {
                    throw std::runtime_error("onelibrary: post-write verification failed, cue " + std::to_string(cueId)
                                             + " is not where it was written");
                }
                const auto links = plan.bankLinks.find(cueId);
                if (kept.columnInt64(1) != (links == plan.bankLinks.end() ? 0 : links->second)) {
                    throw std::runtime_error("onelibrary: post-write verification failed, cue " + std::to_string(cueId)
                                             + " lost a hot cue bank link it kept");
                }
            }
            for (int64_t cueId : plan.droppedCueIds) {
                ReadBackStatement gone(verifyDb, "SELECT (SELECT count(*) FROM cue WHERE cue_id = ? AND content_id = ?) + "
                                                  "(SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?)");
                gone.bindInt64(1, cueId);
                gone.bindInt64(2, contentId);
                gone.bindInt64(3, cueId);
                gone.step();
                if (gone.columnInt64(0) != 0) {
                    throw std::runtime_error("onelibrary: post-write verification failed, cue " + std::to_string(cueId)
                                             + " or a bank link to it is still there");
                }
            }
        }
    });

    // A cue that went while a hot cue bank list held it left that list
    // (#452): never in silence. Said once the write committed, whatever
    // the read-back above could tell, and handed to the save for its
    // summary (setBankLinkDroppedHandler()).
    for (int64_t contentId : contentIds) {
        const RowPlan &plan = plans[contentId];
        for (int64_t cueId : plan.droppedCueIds) {
            const auto links = plan.bankLinks.find(cueId);
            if (links == plan.bankLinks.end() || links->second == 0) {
                continue;
            }
            const auto place = plan.placeOf.find(cueId);
            const std::string detail = place == plan.placeOf.end() ? "cue " + std::to_string(cueId) : place->second;
            std::cerr << "note: onelibrary: content_id " << contentId << ": " << detail << " left "
                      << links->second << " hot cue bank link(s)\n";
            noteBankLinkDropped(detail);
        }
    }

    // Rows written as one name one analysis file, and their tables are
    // copies of it no player reads: one that held other cues than the
    // first row's is brought in line, by decision (writeOneLibraryRow()).
    // Said, so a table that disagreed is not changed in silence: ids and
    // counts only.
    for (int64_t contentId : contentIds) {
        if (contentId != contentIds.front() && tableBefore[contentId] != tableBefore[contentIds.front()]) {
            std::cerr << "note: onelibrary: content_id " << contentId << "'s cue table held "
                      << tableBefore[contentId].size() << " cue row(s) differing from content_id "
                      << contentIds.front() << "'s " << tableBefore[contentIds.front()].size()
                      << " before this write; they name one analysis file, and each now holds its "
                      << cues.size() << "\n";
        }
    }

    // Refresh the staleness baseline to the file's new (post-write) state.
    // Without this, reusing one writer instance across several
    // writeCuesForPath() calls (one write per track) would have every
    // call after the first refuse itself, since the file legitimately
    // changed size/mtime due to this writer's *own* prior write.
    refreshStalenessBaseline();
}

void OneLibraryCueWriter::writePadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad,
                                       const std::optional<CuePoint> &cue, bool moves, const domain::CueLabel &label)
{
    // A cue that moves keeps the name and the colour `label` leaves alone.
    const bool named = !moves || label.name;
    const bool coloured = !moves || label.color;
    // Of a cue that goes elsewhere they are not true, as in writeCueRows().
    const std::string places = placeColumnResetsSql(db);
    const int64_t usec = cue ? static_cast<int64_t>(cue->positionMs * 1000.0) : 0;
    const std::string comment = cue ? domain::withoutTrailingNuls(cue->comment) : std::string();
    const auto bindComment = [&](SqlCipherStatement &statement, int index) {
        if (comment.empty()) {
            statement.bindNull(index);
        } else {
            statement.bindText(index, comment);
        }
    };
    struct Table
    {
        std::vector<int64_t> onPad;  // cue_ids
        std::map<int64_t, std::string> placeOf;  // cue_id -> "pad B at 1:07.751"
        int64_t others = 0;
    };
    std::map<int64_t, Table> before;
    for (const int64_t contentId : contentIds) {
        Table &table = before[contentId];
        SqlCipherStatement rows(db, "SELECT cue_id, kind FROM cue WHERE content_id = ? ORDER BY cue_id");
        rows.bindInt64(1, contentId);
        while (rows.step()) {
            if (rows.columnInt64(1) == pad) {
                table.onPad.push_back(rows.columnInt64(0));
            } else {
                ++table.others;
            }
        }
        for (const domain::CueTableEntry &entry : readCueTable(db, contentId)) {
            if (entry.kind == pad) {
                table.placeOf[entry.cueId] = entry.understood() ? domain::describeCuePlaces({entry.cue})
                                                                : "a cue of kind " + std::to_string(entry.kind);
            }
        }
    }
    // Rows written as one say it once.
    std::set<std::string> leftBankLists;

    db.exec("BEGIN IMMEDIATE;");
    try {
        int64_t nextCueId = cueIdForNewRow(db);
        for (const auto &[contentId, table] : before) {
            // The pad's row stays the row it is, and with it its place in a
            // hot cue bank list; a second one of the pad goes.
            for (std::size_t i = cue ? 1 : 0; i < table.onPad.size(); ++i) {
                SqlCipherStatement linked(db, "SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?");
                linked.bindInt64(1, table.onPad[i]);
                linked.step();
                if (linked.columnInt64(0) > 0) {
                    const auto place = table.placeOf.find(table.onPad[i]);
                    leftBankLists.insert(place == table.placeOf.end() ? "cue " + std::to_string(table.onPad[i]) : place->second);
                }
                for (const char *sql : {"DELETE FROM hotCueBankList_cue WHERE cue_id = ?", "DELETE FROM cue WHERE cue_id = ?"}) {
                    SqlCipherStatement del(db, sql);
                    del.bindInt64(1, table.onPad[i]);
                    del.run();
                }
            }
            if (!cue) {
                continue;
            }
            if (table.onPad.empty()) {
                SqlCipherStatement insert(db, "INSERT INTO cue (content_id, kind, colorTableIndex, cueComment, isActiveLoop, "
                                              "inUsec, outUsec, cue_id) VALUES (?, ?, 0, ?, 0, ?, ?, ?)");
                insert.bindInt64(1, contentId);
                insert.bindInt64(2, pad);
                bindComment(insert, 3);
                insert.bindInt64(4, usec);
                insert.bindInt64(5, usec);
                insert.bindInt64(6, nextCueId++);
                insert.run();
                continue;
            }
            SqlCipherStatement update(db, "UPDATE cue SET isActiveLoop = 0, inUsec = ?, outUsec = ?" + places
                                              + (coloured ? ", colorTableIndex = 0" : "") + (named ? ", cueComment = ?" : "")
                                              + " WHERE cue_id = ?");
            update.bindInt64(1, usec);
            update.bindInt64(2, usec);
            if (named) {
                bindComment(update, 3);
            }
            update.bindInt64(named ? 4 : 3, table.onPad.front());
            update.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back as writeCueRows() does: the pad as meant, and as many other
    // cues as there were.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (const auto &[contentId, table] : before) {
            ReadBackStatement rows(verifyDb, "SELECT kind, inUsec FROM cue WHERE content_id = ?");
            rows.bindInt64(1, contentId);
            int64_t onPad = 0;
            int64_t others = 0;
            bool asMeant = true;
            while (rows.step()) {
                const bool here = rows.columnInt64(0) == pad;
                ++(here ? onPad : others);
                asMeant = asMeant && (!here || rows.columnInt64(1) == usec);
            }
            if (!asMeant || onPad != (cue ? 1 : 0) || others != table.others) {
                throw std::runtime_error("onelibrary: post-write verification failed, content row " + std::to_string(contentId)
                                         + " does not hold hot cue " + std::to_string(pad) + " as written beside its "
                                         + std::to_string(table.others) + " other cue(s)");
            }
        }
    });
    // Said once the write committed, as writeCueRows() says it (#452).
    for (const std::string &detail : leftBankLists) {
        noteBankLinkDropped(detail);
    }
    refreshStalenessBaseline();
}

void OneLibraryCueWriter::labelPadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad,
                                       const domain::CueLabel &label)
{
    const std::string name = domain::withoutTrailingNuls(label.name.value_or(std::string()));
    const std::string columns = std::string(label.name ? "cueComment = ?" : "") + (label.name && label.color ? ", " : "")
        + (label.color ? "colorTableIndex = 0" : "");
    db.exec("BEGIN IMMEDIATE;");
    try {
        for (const int64_t contentId : contentIds) {
            SqlCipherStatement update(db, "UPDATE cue SET " + columns + " WHERE content_id = ? AND kind = ?");
            int index = 1;
            if (label.name && name.empty()) {
                update.bindNull(index++);
            } else if (label.name) {
                update.bindText(index++, name);
            }
            update.bindInt64(index++, contentId);
            update.bindInt64(index, pad);
            update.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (const int64_t contentId : contentIds) {
            ReadBackStatement rows(verifyDb, "SELECT cueComment, colorTableIndex FROM cue WHERE content_id = ? AND kind = ?");
            rows.bindInt64(1, contentId);
            rows.bindInt64(2, pad);
            while (rows.step()) {
                if ((label.name && (rows.columnIsNull(0) ? std::string() : rows.columnText(0)) != name)
                    || (label.color && rows.columnInt64(1) != 0)) {
                    throw std::runtime_error("onelibrary: post-write verification failed, content row "
                                             + std::to_string(contentId) + " does not hold the name and colour written to hot cue "
                                             + std::to_string(pad));
                }
            }
        }
    });
    refreshStalenessBaseline();
}

void OneLibraryCueWriter::splitPadRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds, int pad,
                                       rekordbox::RekordboxCueWriter::PadSplit split, int toPad)
{
    using Split = rekordbox::RekordboxCueWriter::PadSplit;
    struct Table
    {
        std::optional<int64_t> hot;  // cue_ids
        std::optional<int64_t> loop;
        std::map<int64_t, std::string> placeOf;  // cue_id -> "pad B at 1:07.751"
        int64_t rows = 0;
    };
    std::map<int64_t, Table> before;
    for (const int64_t contentId : contentIds) {
        Table &table = before[contentId];
        for (const domain::CueTableEntry &entry : readCueTable(db, contentId)) {
            ++table.rows;
            // Asked before the save (CuePadChange::plan()): a row there
            // now came in between, and nothing of it goes unseen.
            if (split == Split::MoveLoop && entry.kind == toPad) {
                throw std::runtime_error("onelibrary: content row " + std::to_string(contentId) + " has a cue on hot cue "
                                         + std::to_string(toPad) + " already");
            }
            if (entry.kind != pad) {
                continue;
            }
            std::optional<int64_t> &slot = entry.cue.isLoop ? table.loop : table.hot;
            if (slot) {
                throw std::runtime_error("onelibrary: content row " + std::to_string(contentId) + " has two "
                                         + (entry.cue.isLoop ? "loops" : "hot cues") + " on hot cue " + std::to_string(pad));
            }
            slot = entry.cueId;
            table.placeOf[entry.cueId] = domain::describeCuePlaces({entry.cue});
        }
    }
    std::set<std::string> leftBankLists;
    db.exec("BEGIN IMMEDIATE;");
    try {
        const auto drop = [&](const Table &table, int64_t cueId) {
            SqlCipherStatement linked(db, "SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?");
            linked.bindInt64(1, cueId);
            linked.step();
            if (linked.columnInt64(0) > 0) {
                leftBankLists.insert(table.placeOf.at(cueId));
            }
            for (const char *sql : {"DELETE FROM hotCueBankList_cue WHERE cue_id = ?", "DELETE FROM cue WHERE cue_id = ?"}) {
                SqlCipherStatement del(db, sql);
                del.bindInt64(1, cueId);
                del.run();
            }
        };
        for (const auto &[contentId, table] : before) {
            if (split == Split::MoveLoop) {
                if (table.loop) {
                    SqlCipherStatement update(db, "UPDATE cue SET kind = ? WHERE cue_id = ?");
                    update.bindInt64(1, toPad);
                    update.bindInt64(2, *table.loop);
                    update.run();
                }
                continue;
            }
            const std::optional<int64_t> &goes = split == Split::KeepHot ? table.loop : table.hot;
            if (goes) {
                drop(table, *goes);
            }
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back: the rows as meant, and as many others as there were.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (const auto &[contentId, table] : before) {
            ReadBackStatement rows(verifyDb, "SELECT cue_id, kind FROM cue WHERE content_id = ?");
            rows.bindInt64(1, contentId);
            int64_t count = 0;
            bool asMeant = true;
            while (rows.step()) {
                ++count;
                const int64_t id = rows.columnInt64(0);
                const int64_t kind = rows.columnInt64(1);
                if (split == Split::MoveLoop && table.loop && id == *table.loop) {
                    asMeant = asMeant && kind == toPad;
                } else if (split != Split::MoveLoop && id == (split == Split::KeepHot ? table.loop : table.hot)) {
                    asMeant = false;
                } else if (id == table.hot || id == table.loop) {
                    asMeant = asMeant && kind == pad;
                }
            }
            const bool removed = split != Split::MoveLoop && (split == Split::KeepHot ? table.loop : table.hot);
            if (!asMeant || count != table.rows - (removed ? 1 : 0)) {
                throw std::runtime_error("onelibrary: post-write verification failed, content row " + std::to_string(contentId)
                                         + " does not hold hot cue " + std::to_string(pad) + " as written");
            }
        }
    });
    for (const std::string &detail : leftBankLists) {
        noteBankLinkDropped(detail);
    }
    refreshStalenessBaseline();
}

void OneLibraryCueWriter::removeCueRows(const std::vector<std::pair<int64_t, int64_t>> &pairs)
{
    // Each pair once: a pair named twice would be counted twice below.
    const std::set<std::pair<int64_t, int64_t>> contentAndCueIds(pairs.begin(), pairs.end());
    if (contentAndCueIds.empty()) {
        return;
    }
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    // How many cue rows each content row has now, for the read-back.
    std::map<int64_t, int64_t> before;
    for (const auto &[contentId, cueId] : contentAndCueIds) {
        SqlCipherStatement owned(db, "SELECT count(*) FROM cue WHERE cue_id = ? AND content_id = ?");
        owned.bindInt64(1, cueId);
        owned.bindInt64(2, contentId);
        owned.step();
        if (owned.columnInt64(0) != 1) {
            throw OneLibraryRowMissing("onelibrary: cue " + std::to_string(cueId) + " is not a cue of content row "
                                       + std::to_string(contentId));
        }
        if (!before.contains(contentId)) {
            SqlCipherStatement count(db, "SELECT count(*) FROM cue WHERE content_id = ?");
            count.bindInt64(1, contentId);
            count.step();
            before[contentId] = count.columnInt64(0);
        }
    }

    db.exec("BEGIN IMMEDIATE;");
    try {
        for (const auto &[contentId, cueId] : contentAndCueIds) {
            // The bank links first, while the cue they name is there, as
            // writeCueRows() does.
            SqlCipherStatement delBank(db, "DELETE FROM hotCueBankList_cue WHERE cue_id = ?");
            delBank.bindInt64(1, cueId);
            delBank.run();
            SqlCipherStatement del(db, "DELETE FROM cue WHERE cue_id = ? AND content_id = ?");
            del.bindInt64(1, cueId);
            del.bindInt64(2, contentId);
            del.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back on the other connection: those rows and their links gone,
    // every other cue row of those content rows still there.
    std::map<int64_t, int64_t> removed;
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (const auto &[contentId, cueId] : contentAndCueIds) {
            ++removed[contentId];
            ReadBackStatement gone(verifyDb, "SELECT (SELECT count(*) FROM cue WHERE cue_id = ?) + "
                                              "(SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = ?)");
            gone.bindInt64(1, cueId);
            gone.bindInt64(2, cueId);
            gone.step();
            if (gone.columnInt64(0) != 0) {
                throw std::runtime_error("onelibrary: post-write verification failed, cue " + std::to_string(cueId)
                                         + " or its bank link is still there");
            }
        }
        for (const auto &[contentId, count] : before) {
            ReadBackStatement left(verifyDb, "SELECT count(*) FROM cue WHERE content_id = ?");
            left.bindInt64(1, contentId);
            left.step();
            if (left.columnInt64(0) != count - removed[contentId]) {
                throw std::runtime_error("onelibrary: post-write verification failed, content row "
                                         + std::to_string(contentId) + " lost cues it was meant to keep");
            }
        }
    });
    refreshStalenessBaseline();
}

std::vector<domain::CueTableEntry> OneLibraryCueWriter::cueTableOf(int64_t contentId)
{
    return readCueTable(askConnection(), contentId);
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsNamingAnalysisSet(const std::string &analyzePath)
{
    SqlCipherDb &db = writeConnection();
    const std::vector<std::string> keys = rekordbox::analysisFileSetKeys(analyzePath);
    std::vector<int64_t> ids;
    if (keys.empty() || !hasAnalysisPathColumn(db)) {
        return ids;
    }
    // Only the rows whose stored analysis path holds the set's folder can
    // name it; a folder LIKE cannot fold has every row keyed.
    SqlCipherStatement scan(db, "SELECT content_id, CAST(analysisDataFilePath AS TEXT) FROM content WHERE "
                                    + std::string(AnalysisPathLike) + " AND analysisDataFilePath <> '' ORDER BY content_id");
    scan.bindText(1, likeAnyPathWithPart(parentPartOf(keys.front())).value_or("%"));
    while (scan.step()) {
        if (scan.columnIsNull(1)) {
            continue;
        }
        // By the stored path's own set key: any letters, any of the three
        // files, any prefix before the PIONEER folder.
        const std::vector<std::string> stored = rekordbox::analysisFileSetKeys(scan.columnText(1));
        if (!stored.empty() && stored.front() == keys.front()) {
            ids.push_back(scan.columnInt64(0));
        }
    }
    return ids;
}

std::optional<std::string> OneLibraryCueWriter::storedPathOf(int64_t contentId)
{
    SqlCipherStatement find(askConnection(), "SELECT path FROM content WHERE content_id = ?");
    find.bindInt64(1, contentId);
    if (!find.step() || find.columnIsNull(0)) {
        return std::nullopt;
    }
    std::string path = find.columnText(0);
    return path.empty() ? std::nullopt : std::optional<std::string>(std::move(path));
}

std::optional<std::string> OneLibraryCueWriter::analysisPathOf(int64_t contentId)
{
    SqlCipherDb &db = askConnection();
    const auto files = analysisFilesOf(db, {contentId}, hasAnalysisPathColumn(db));
    return files.empty() ? std::nullopt : std::optional<std::string>(files.front());
}

std::map<int64_t, domain::TrackAnnotation> OneLibraryCueWriter::annotations()
{
    SqlCipherDb &db = writeConnection();
    // OneLibraryReader's rule: a database without the rating or djComment
    // column has no stars and no comment, rather than a failing SELECT (#424).
    bool hasRating = false;
    bool hasDjComment = false;
    {
        SqlCipherStatement columns(db, "PRAGMA table_info(content)");
        while (columns.step()) {
            const std::string column = columns.columnText(1);
            hasRating = hasRating || column == "rating";
            hasDjComment = hasDjComment || column == "djComment";
        }
    }
    SqlCipherStatement read(db, std::string("SELECT content_id, ") + (hasRating ? "rating" : "NULL") + ", "
                                    + (hasDjComment ? "djComment" : "NULL") + " FROM content");
    std::map<int64_t, domain::TrackAnnotation> byId;
    while (read.step()) {
        domain::TrackAnnotation now;
        // OneLibraryReader's rule: 0 or NULL is no stars, and so is
        // anything past 5.
        if (!read.columnIsNull(1) && read.columnInt64(1) > 0 && read.columnInt64(1) <= 5) {
            now.rating = static_cast<int>(read.columnInt64(1));
        }
        now.comment = read.columnText(2);
        byId.emplace(read.columnInt64(0), std::move(now));
    }
    return byId;
}

std::optional<std::vector<CuePoint>> OneLibraryCueWriter::analysisFileCuesOf(int64_t contentId)
{
    SqlCipherDb &db = writeConnection();
    const auto files = analysisFilesOf(db, {contentId}, hasAnalysisPathColumn(db));
    if (files.empty()) {
        return std::nullopt;
    }
    try {
        // Read by the scan's rule (domain::cueListsRead), so a row the
        // check would leave alone is left alone here too.
        domain::Track::CueListsCheck check = domain::Track::CueListsCheck::NotChecked;
        auto cues = rekordbox::readAnalysisFileCues(*rekordbox::anlzSourceForPioneerRoot(m_anlzRoot), files.front(),
                                                    &check);
        return cues && domain::cueListsRead(check) ? cues : std::nullopt;
    } catch (const rekordbox::AnalysisFileUnreadable &) {
        return std::nullopt;
    }
}

bool OneLibraryCueWriter::hasAnalysisPathColumn(SqlCipherDb &db)
{
    // Fixed for the database's life, so asked once per writer.
    if (!m_hasAnalysisPathColumn) {
        bool found = false;
        SqlCipherStatement columns(db, "PRAGMA table_info(content)");
        while (columns.step()) {
            found = found || columns.columnText(1) == "analysisDataFilePath";
        }
        m_hasAnalysisPathColumn = found;
    }
    return *m_hasAnalysisPathColumn;
}

std::vector<std::string> OneLibraryCueWriter::cueFilesForPath(const std::string &filePath)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    try {
        return cueFilesOfRows(db, contentIdsOfFile(db, toContentPath(m_stickRoot, filePath)));
    } catch (const OneLibraryRowMissing &) {
        return {};  // no row, nothing writeCuesForPath() could write
    }
}

std::vector<std::string> OneLibraryCueWriter::cueFilesForContent(int64_t contentId)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    try {
        return cueFilesOfRows(db, theRow(db, contentId));
    } catch (const OneLibraryRowMissing &) {
        return {};  // no row, nothing writeCuesForContents() could write
    }
}

std::vector<std::string> OneLibraryCueWriter::cueFilesOfRows(SqlCipherDb &db, const std::vector<int64_t> &contentIds)
{
    std::vector<std::string> files;
    for (const std::string &analysisFile : analysisFilesOf(db, contentIds, hasAnalysisPathColumn(db))) {
        for (std::string &file : rekordbox::rekordboxCueFilesFor(m_anlzRoot, analysisFile)) {
            // One that will not say stays in the list (#415): left out, it
            // counts as absent to the backup and to "are all written".
            const Looked looked = lookAt(pathFromUtf8(file));
            if (looked.isFile() || looked.cannotTell()) {
                files.push_back(std::move(file));
            }
        }
    }
    return files;
}

void OneLibraryCueWriter::setBeforeCueFileWrite(std::function<void(const std::string &file)> hook)
{
    m_beforeCueFileWrite = std::move(hook);
}

namespace
{

bool hasColumn(SqlCipherDb &db, const std::string &table, const std::string &column)
{
    SqlCipherStatement stmt(db, "SELECT count(*) FROM pragma_table_info(?) WHERE name = ?");
    stmt.bindText(1, table);
    stmt.bindText(2, column);
    return stmt.step() && stmt.columnInt64(0) > 0;
}

void runWithId(SqlCipherDb &db, const std::string &sql, int64_t id)
{
    SqlCipherStatement stmt(db, sql);
    stmt.bindInt64(1, id);
    stmt.run();
}

// The rows outside content, cue and playlist_content that name a removed
// track (#139): its play history, its My Tag rows and the recommendation
// pairs it is in. Left behind, they name a content_id no row has. With a
// survivor (a duplicate replaced), history and My Tag move onto it the way
// playlist entries do; a recommendation is a pair rekordbox computed for
// the removed row, so it goes. A table this database lacks (the oldest
// exports, and the minimal ones tests build) has nothing to clean up.
void dropOtherReferences(SqlCipherDb &db, int64_t doomed, std::optional<int64_t> survivor)
{
    if (hasColumn(db, "history_content", "content_id")) {
        if (survivor) {
            // Every play stays a play, of the copy that is left; a track
            // played twice is in a history twice, so nothing is merged.
            SqlCipherStatement move(db, "UPDATE history_content SET content_id = ? WHERE content_id = ?");
            move.bindInt64(1, *survivor);
            move.bindInt64(2, doomed);
            move.run();
        } else {
            runWithId(db, "DELETE FROM history_content WHERE content_id = ?", doomed);
        }
    }
    if (hasColumn(db, "myTag_content", "content_id")) {
        if (survivor) {
            // The playlist rule: a tag the survivor already has is not
            // given to it twice.
            SqlCipherStatement move(db,
                                    "UPDATE myTag_content SET content_id = ? WHERE content_id = ? AND myTag_id NOT IN "
                                    "(SELECT myTag_id FROM myTag_content WHERE content_id = ?)");
            move.bindInt64(1, *survivor);
            move.bindInt64(2, doomed);
            move.bindInt64(3, *survivor);
            move.run();
        }
        runWithId(db, "DELETE FROM myTag_content WHERE content_id = ?", doomed);
    }
    if (hasColumn(db, "recommendedLike", "content_id_1") && hasColumn(db, "recommendedLike", "content_id_2")) {
        SqlCipherStatement drop(db, "DELETE FROM recommendedLike WHERE content_id_1 = ? OR content_id_2 = ?");
        drop.bindInt64(1, doomed);
        drop.bindInt64(2, doomed);
        drop.run();
    }
}

// property.numberOfContents, which rekordbox keeps equal to the number of
// content rows (#139), restated after a removal.
void restateNumberOfContents(SqlCipherDb &db)
{
    if (hasColumn(db, "property", "numberOfContents")) {
        db.exec("UPDATE property SET numberOfContents = (SELECT count(*) FROM content);");
    }
}

// Defined with the playlist edits below.
void renumberPlaylistContent(SqlCipherDb &db, int64_t playlistId);

}  // namespace

void OneLibraryCueWriter::removeTrackByPath(const std::string &filePath)
{
    // Same staleness guard as writeCuesForPath(), see its own comment
    // for the reasoning.
    checkNotStale();

    // Every row listing the file; see contentIdsOfFile().
    removeTracksByContentIds(contentIdsOfFile(writeConnection(), toContentPath(m_stickRoot, filePath)));
}

void OneLibraryCueWriter::removeTracksByContentIds(const std::vector<int64_t> &contentIds)
{
    checkNotStale();
    if (contentIds.empty()) {
        return;
    }
    SqlCipherDb &db = writeConnection();
    {
        db.exec("BEGIN IMMEDIATE;");
        try {
            // No FK/cascade enforcement exists anywhere in this schema
            // (no declared constraints confirmed, and PRAGMA
            // foreign_keys is never set for this connection). Every
            // dependent table is deleted explicitly, in dependency
            // order, exactly like writeCuesForPath()'s own
            // hotCueBankList_cue -> cue ordering, extended one level up
            // to content itself.
            std::set<int64_t> playlists;
            for (int64_t contentId : contentIds) {
                {
                    SqlCipherStatement in(db, "SELECT DISTINCT playlist_id FROM playlist_content WHERE content_id = ?");
                    in.bindInt64(1, contentId);
                    while (in.step()) {
                        playlists.insert(in.columnInt64(0));
                    }
                }
                {
                    SqlCipherStatement delBank(db,
                                                "DELETE FROM hotCueBankList_cue WHERE cue_id IN "
                                                "(SELECT cue_id FROM cue WHERE content_id = ?)");
                    delBank.bindInt64(1, contentId);
                    delBank.run();
                }
                {
                    SqlCipherStatement delCue(db, "DELETE FROM cue WHERE content_id = ?");
                    delCue.bindInt64(1, contentId);
                    delCue.run();
                }
                {
                    SqlCipherStatement delPlaylist(db, "DELETE FROM playlist_content WHERE content_id = ?");
                    delPlaylist.bindInt64(1, contentId);
                    delPlaylist.run();
                }
                dropOtherReferences(db, contentId, std::nullopt);
                {
                    m_rowsByPathKey.reset();
                    SqlCipherStatement delContent(db, "DELETE FROM content WHERE content_id = ?");
                    delContent.bindInt64(1, contentId);
                    delContent.run();
                }
            }
            // No gap where the track was, as when an entry is taken out.
            for (int64_t playlistId : playlists) {
                renumberPlaylistContent(db, playlistId);
            }
            restateNumberOfContents(db);
            db.exec("COMMIT;");
        } catch (...) {
            try {
                db.exec("ROLLBACK;");
            } catch (...) {
            }
            throw;
        }
    }  // db closed here

    // Correctness verification: re-open fresh and confirm the row (and
    // its dependents) are actually gone, same "re-read the committed
    // result before trusting it" convention as writeCuesForPath(). By
    // the rows removed rather than by the path asked about, which can be
    // spelled in another letter case than theirs.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(verifyDb, "SELECT count(*) FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            if (verify.columnInt64(0) != 0) {
                throw std::runtime_error("onelibrary: post-removal verification failed, content row still present");
            }
        }
    });

    // Refresh the staleness baseline, see writeCuesForPath()'s own
    // comment for why this matters when one writer instance is reused
    // across several calls.
    refreshStalenessBaseline();
}

namespace
{
std::vector<std::pair<int64_t, std::string>> contentPathsIn(SqlCipherDb &db)
{
    std::vector<std::pair<int64_t, std::string>> rows;
    SqlCipherStatement scan(db, "SELECT content_id, path FROM content WHERE path IS NOT NULL ORDER BY content_id");
    while (scan.step()) {
        rows.emplace_back(scan.columnInt64(0), scan.columnText(1));
    }
    return rows;
}
}  // namespace

StickDatabaseRead oneLibraryDatabaseRead(const std::string &pioneerRoot, ReadFor purpose)
{
    return StickDatabaseRead(pathFromUtf8(pioneerRoot), std::filesystem::path("rekordbox") / "exportLibrary.db",
                             StickDatabaseRead::Copy::Always, StickDatabaseRead::IfNoCopy::Make, purpose);
}

std::vector<std::pair<int64_t, std::string>> oneLibraryContentPaths(const std::string &pioneerRoot)
{
    // From a copy, always: exportLibrary.db is in WAL mode (rekordbox
    // writes it so), and its header is encrypted, so it cannot be told
    // from the bytes the way a plain SQLite file can. See
    // database_read_copy.hpp.
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    return contentPathsIn(opened);
}

std::vector<OneLibraryContentRow> oneLibraryContentRows(const std::string &pioneerRoot)
{
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
    bool hasComment = false;
    {
        SqlCipherStatement probe(opened, "SELECT count(*) FROM pragma_table_info('content') WHERE name = 'djComment'");
        hasComment = probe.step() && probe.columnInt64(0) > 0;
    }
    // The reader's genre rule (OneLibraryReader): NULL or 0 is none, and so
    // is an empty name; an id no genre row has is none, unread.
    bool hasGenre = false;
    {
        SqlCipherStatement probe(opened, "SELECT (SELECT count(*) FROM pragma_table_info('content') WHERE name = "
                                         "'genre_id') * (SELECT count(*) FROM pragma_table_info('genre'))");
        hasGenre = probe.step() && probe.columnInt64(0) > 0;
    }
    std::vector<OneLibraryContentRow> rows;
    SqlCipherStatement scan(opened, std::string("SELECT c.content_id, c.path, ")
                                        + (hasComment ? "c.djComment" : "NULL") + ", c.rating, typeof(c.rating), "
                                        + (hasGenre ? "g.name, (c.genre_id IS NOT NULL AND c.genre_id != 0 AND "
                                                      "g.genre_id IS NULL)"
                                                    : "NULL, 0")
                                        + " FROM content c"
                                        + (hasGenre ? " LEFT JOIN genre g ON g.genre_id = c.genre_id" : "")
                                        + " WHERE c.path IS NOT NULL ORDER BY c.content_id");
    while (scan.step()) {
        OneLibraryContentRow row{scan.columnInt64(0), scan.columnText(1), scan.columnText(2), std::nullopt};
        // annotations()' rule: 0, NULL or past 5 is no stars.
        if (!scan.columnIsNull(3) && scan.columnInt64(3) > 0 && scan.columnInt64(3) <= 5) {
            row.rating = static_cast<int>(scan.columnInt64(3));
        }
        const std::string type = scan.columnText(4);
        row.ratingReadable = type == "null"
            || (type == "integer" && scan.columnInt64(3) >= 0 && scan.columnInt64(3) <= 5);
        row.genre = scan.columnText(5);
        row.genreReadable = scan.columnInt64(6) == 0;
        rows.push_back(std::move(row));
    }
    return rows;
}

namespace
{
// A row's rating from a statement whose columns `at` and `at + 1` are
// typeof(rating) and rating (#440).
OneLibraryRatingAsRead ratingAsReadFrom(int64_t contentId, SqlCipherStatement &read, int at)
{
    const std::string type = read.columnText(at);
    if (type == "null") {
        return {contentId, std::nullopt, true};
    }
    if (type == "integer") {
        return {contentId, read.columnInt64(at + 1), true};
    }
    return {contentId, std::nullopt, false};
}
}  // namespace

std::map<std::string, OneLibraryRatingsAsRead> oneLibraryRatingsOf(const std::string &pioneerRoot,
                                                                   const std::vector<std::string> &filePaths,
                                                                   OneLibraryRatingsLeftOut *leftOut)
{
    std::map<std::string, OneLibraryRatingsAsRead> found;
    if (filePaths.empty()) {
        return found;
    }
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    if (leftOut) {
        // No rating column: no rating to read, now or at Save, rather than
        // a failing SELECT taken for a passing fault.
        bool hasRating = false;
        SqlCipherStatement columns(opened, "PRAGMA table_info(content)");
        while (columns.step()) {
            hasRating = hasRating || columns.columnText(1) == "rating";
        }
        if (!hasRating) {
            leftOut->noRatingColumn = true;
            return found;
        }
    }
    struct Stored
    {
        std::string path;
        OneLibraryRatingAsRead rating;
    };
    std::vector<Stored> rows;
    std::map<std::string, std::vector<std::size_t>> exact;
    {
        // The one query: every row, matched below as contentIdsMatching()
        // matches, rather than one lookup per file.
        SqlCipherStatement scan(opened, "SELECT content_id, path, typeof(rating), rating FROM content "
                                        "WHERE path IS NOT NULL ORDER BY content_id");
        while (scan.step()) {
            rows.push_back({scan.columnText(1), ratingAsReadFrom(scan.columnInt64(0), scan, 2)});
            exact[rows.back().path].push_back(rows.size() - 1);
        }
    }
    // As the save's writer names the stick (sharedOneLibraryWriter()).
    const std::string stickRoot = pathToUtf8(pathFromUtf8(pioneerRoot).parent_path());
    paths::FolderNames folders;
    const AskedStick stick{stickRoot, folders};
    // Keyed only when a file has no row in its exact spelling.
    std::optional<std::map<std::string, std::vector<std::size_t>>> byKey;
    for (const std::string &filePath : filePaths) {
        if (found.count(filePath)) {
            continue;
        }
        const std::string contentPath = toContentPath(stickRoot, filePath);
        OneLibraryRatingsAsRead ratings;
        if (const auto it = exact.find(contentPath); it != exact.end()) {
            for (const std::size_t i : it->second) {
                ratings.push_back(rows[i].rating);
            }
            found.emplace(filePath, std::move(ratings));
            continue;
        }
        const std::string wanted = application::normalizedPathKey(contentPath);
        if (!byKey) {
            byKey.emplace();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                (*byKey)[application::normalizedPathKey(rows[i].path)].push_back(i);
            }
        }
        const auto it = wanted.empty() ? byKey->end() : byKey->find(wanted);
        bool undecided = false;
        if (it != byKey->end()) {
            std::set<std::string> spellings;
            for (const std::size_t i : it->second) {
                spellings.insert(rows[i].path);
            }
            const OtherSpelling spelling = otherSpellingOf(spellings, contentPath, &stick);
            undecided = spelling.undecided();
            for (const std::size_t i : it->second) {
                if (rows[i].path == spelling.path) {
                    ratings.push_back(rows[i].rating);
                }
            }
        }
        if (!undecided) {
            found.emplace(filePath, std::move(ratings));
        } else if (leftOut) {
            leftOut->twoSpellings.insert(filePath);
        }
    }
    return found;
}

std::vector<std::pair<int64_t, std::string>> OneLibraryCueWriter::contentPaths()
{
    checkNotStale();
    return contentPathsIn(verifyConnection());
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsOfFile(SqlCipherDb &db, const std::string &contentPath)
{
    const AskedStick stick{m_stickRoot, m_folders};
    return contentIdsAt(db, contentPath, &stick);
}

bool OneLibraryCueWriter::hasTrackAtPath(const std::string &filePath)
{
    checkNotStale();
    const AskedStick stick{m_stickRoot, m_folders};
    return !contentIdsMatching(writeConnection(), toContentPath(m_stickRoot, filePath), &stick).empty();
}

OneLibraryCueWriter::ScannedRow OneLibraryCueWriter::scannedRow(int64_t contentId,
                                                               const std::string &scannedFilePath)
{
    checkNotStale();
    SqlCipherStatement find(writeConnection(), "SELECT path FROM content WHERE content_id = ?");
    find.bindInt64(1, contentId);
    if (!find.step()) {
        return ScannedRow::Gone;
    }
    // Joined as the reader joins it, so an unchanged row is byte for byte.
    const std::string stored = find.columnText(0);
    const std::string now = stored.empty()
        ? stored
        : rekordbox::trackFilePathOnStick(paths::normalStickRootForCatalogPath(m_pioneerRoot), stored);
    return now == scannedFilePath ? ScannedRow::AsScanned : ScannedRow::Changed;
}

void OneLibraryCueWriter::removeTrackByPathReplacingWith(const std::string &doomedFilePath,
                                                           const std::string &survivorFilePath)
{
    // Same staleness guard as writeCuesForPath(), see its own comment
    // for the reasoning.
    checkNotStale();

    std::string doomedContentPath = toContentPath(m_stickRoot, doomedFilePath);
    std::string survivorContentPath = toContentPath(m_stickRoot, survivorFilePath);
    SqlCipherDb &db = writeConnection();

    // Both lookups throw OneLibraryRowMissing, and a caller cannot tell
    // from the exception which side was missing -- which matters, because
    // the two mean opposite things. A doomed copy this catalog does not
    // list is nothing to do; a SURVIVOR it does not list means the row
    // that would be removed has nothing to be repointed at, and removing
    // it anyway would take the track out of this catalog entirely. The
    // message names the side so a caller's log and refusal can too.
    std::vector<int64_t> doomedIds;
    try {
        doomedIds = contentIdsAt(db, doomedContentPath, ByKeyAlone);
    } catch (const OneLibraryRowInTwoSpellings &) {
        // Not "no row": rows name the copy in two spellings, and the
        // caller is told so, still as a OneLibraryRowMissing to one that
        // takes it as one.
        throw OneLibraryRowInTwoSpellings("onelibrary: content rows name the copy being removed in two spellings, path "
                                          + doomedContentPath);
    } catch (const OneLibraryRowMissing &) {
        throw OneLibraryRowMissing("onelibrary: no content row for the copy being removed, path "
                                   + doomedContentPath);
    }
    if (removedRowIsAnotherFile(doomedIds.front(), doomedContentPath, doomedFilePath)) {
        throw OneLibraryRowMissing("onelibrary: no content row for the copy being removed, path " + doomedContentPath
                                   + "; " + storedPathOf(doomedIds.front()).value_or(std::string())
                                   + " is another file");
    }
    // Any one of the survivor's rows will do to repoint playlists at.
    int64_t survivorId = 0;
    try {
        survivorId = contentIdsAt(db, survivorContentPath, ByKeyAlone).front();
    } catch (const OneLibraryRowMissing &) {
        throw OneLibrarySurvivorMissing("onelibrary: the copy being kept has no content row, path "
                                        + survivorContentPath);
    }

    // The survivor's own row is in this list when both paths are the
    // same file, which is what two catalog rows for one file look like
    // from here. Skipped rather than refused, because exportLibrary.db
    // does list one file under several rows (193 files on RV2): the
    // OTHER rows at that path are real duplicates and removing them is
    // exactly the job. Only when there is nothing left but the
    // survivor's own row is there nothing to do.
    if (std::all_of(doomedIds.begin(), doomedIds.end(), [survivorId](int64_t id) { return id == survivorId; })) {
        throw OneLibrarySameRow("onelibrary: the copy to remove and the copy to keep are the same content row, id="
                                + std::to_string(survivorId));
    }
    refuseKeptRowOfNoFile(survivorId, survivorContentPath, survivorFilePath, doomedFilePath);
    for (int64_t doomedId : doomedIds) {
        if (doomedId != survivorId) {
            removeTrackByIdReplacingWith(doomedId, survivorId);
        }
    }
}

bool OneLibraryCueWriter::removedRowIsAnotherFile(int64_t removedId, const std::string &removedContentPath,
                                                  const std::string &removedFilePath)
{
    // A row in another spelling may be another file's (#417, #432). A file
    // that cannot be looked at counts as there, and as another one.
    const std::string stored = storedPathOf(removedId).value_or(std::string());
    if (stored == removedContentPath) {
        return false;
    }
    const auto named = pathFromUtf8(rekordbox::trackFilePathOnStick(m_stickRoot, stored));
    paths::FolderNames folders;
    return !lookAt(named).notThere()
           && paths::sameFileOnStick(pathToUtf8(named), removedFilePath, folders) != std::optional<bool>(true);
}

OneLibraryCueWriter::KeptRowInPlus OneLibraryCueWriter::keptRowOf(int64_t survivorId, const std::string &contentPath,
                                                                  const std::string &keptFilePath,
                                                                  const std::string &removedFilePath)
{
    // Stricter than the removed copy's look above: a row whose file is gone
    // is fine to remove, and no place to send playlists (#439).
    const std::optional<std::string> stored = storedPathOf(survivorId);
    if (!stored) {
        return KeptRowInPlus::NotListed;
    }
    if (*stored == contentPath) {
        return KeptRowInPlus::Fine;
    }
    const auto named = pathFromUtf8(rekordbox::trackFilePathOnStick(m_stickRoot, *stored));
    const Looked there = lookAt(named);
    if (there.cannotTell()) {
        return KeptRowInPlus::CannotTell;
    }
    if (there.isFile()) {
        const Looked kept = lookAt(pathFromUtf8(keptFilePath));
        if (kept.cannotTell()) {
            return KeptRowInPlus::CannotTell;
        }
        if (kept.notThere()) {
            return KeptRowInPlus::RowOfAnotherFile;  // a file, and not the kept one, which is gone
        }
        paths::FolderNames folders;
        const std::optional<bool> same = paths::sameFileOnStick(pathToUtf8(named), keptFilePath, folders);
        if (!same) {
            return KeptRowInPlus::CannotTell;
        }
        return *same ? KeptRowInPlus::Fine : KeptRowInPlus::RowOfAnotherFile;
    }
    if (!there.notThere()) {
        return KeptRowInPlus::RowOfAnotherFile;  // a folder, or something else that is no file
    }
    // The row names nothing on the stick. With every copy's file gone too
    // there is no other file it could be: one place, spelled otherwise, is
    // the kept copy's row (#434, #444).
    const auto gone = [](const std::string &file) {
        if (file.empty()) {
            return std::optional<bool>(true);
        }
        const Looked looked = lookAt(pathFromUtf8(file));
        return looked.cannotTell() ? std::nullopt : std::optional<bool>(looked.notThere());
    };
    const std::optional<bool> keptGone = gone(keptFilePath);
    const std::optional<bool> removedGone = gone(removedFilePath);
    if (!keptGone || !removedGone) {
        return KeptRowInPlus::CannotTell;
    }
    if (*keptGone && *removedGone
        && application::normalizedPathKey(*stored) == application::normalizedPathKey(contentPath)) {
        return KeptRowInPlus::Fine;
    }
    return KeptRowInPlus::RowOfAnotherFile;
}

void OneLibraryCueWriter::refuseKeptRowOfNoFile(int64_t survivorId, const std::string &contentPath,
                                                const std::string &filePath, const std::string &removedFilePath)
{
    switch (keptRowOf(survivorId, contentPath, filePath, removedFilePath)) {
    case KeptRowInPlus::Fine:
    case KeptRowInPlus::NoWork:
        return;
    case KeptRowInPlus::NotListed:
        throw OneLibrarySurvivorMissing("onelibrary: the copy being kept has no content row, path " + contentPath);
    case KeptRowInPlus::TwoSpellings:  // not keptRowOf()'s, which has the one row
    case KeptRowInPlus::CannotTell:
        throw OneLibrarySurvivorMissing("onelibrary: the copy being kept has no content row, path " + contentPath
                                        + "; " + storedPathOf(survivorId).value_or(std::string())
                                        + " could not be looked at");
    case KeptRowInPlus::RowOfAnotherFile:
        break;
    }
    throw OneLibrarySurvivorMissing("onelibrary: the copy being kept has no content row, path " + contentPath + "; "
                                    + storedPathOf(survivorId).value_or(std::string()) + " is not its file");
}

bool OneLibraryCueWriter::hasContentRow(int64_t contentId)
{
    SqlCipherStatement count(askConnection(), "SELECT count(*) FROM content WHERE content_id = ?");
    count.bindInt64(1, contentId);
    return count.step() && count.columnInt64(0) > 0;
}

OneLibraryCueWriter::KeptRowInPlus OneLibraryCueWriter::keptRowFor(const std::string &removedFilePath,
                                                                   const std::string &keptFilePath)
{
    try {
        const std::string removedContentPath = toContentPath(m_stickRoot, removedFilePath);
        const std::string keptContentPath = toContentPath(m_stickRoot, keptFilePath);
        SqlCipherDb &db = askConnection();
        std::vector<int64_t> removedIds;
        try {
            removedIds = contentIdsAt(db, removedContentPath, ByKeyAlone);
        } catch (const OneLibraryRowMissing &) {
            return KeptRowInPlus::NoWork;  // two spellings included, as the removal takes them
        }
        if (removedRowIsAnotherFile(removedIds.front(), removedContentPath, removedFilePath)) {
            return KeptRowInPlus::NoWork;
        }
        int64_t keptId = 0;
        try {
            keptId = contentIdsAt(db, keptContentPath, ByKeyAlone).front();
        } catch (const OneLibraryRowInTwoSpellings &) {
            return KeptRowInPlus::TwoSpellings;
        } catch (const OneLibraryRowMissing &) {
            return KeptRowInPlus::NotListed;
        }
        if (std::all_of(removedIds.begin(), removedIds.end(), [keptId](int64_t id) { return id == keptId; })) {
            return KeptRowInPlus::NoWork;
        }
        return keptRowOf(keptId, keptContentPath, keptFilePath, removedFilePath);
    } catch (const std::exception &) {
        return KeptRowInPlus::CannotTell;
    }
}

OneLibraryCueWriter::KeptRowInPlus OneLibraryCueWriter::keptRowForId(int64_t removedContentId,
                                                                     const std::string &keptFilePath)
{
    try {
        // Asked of the row, not of its path: the writer removes a row with
        // an empty path too.
        if (!hasContentRow(removedContentId)) {
            return KeptRowInPlus::NoWork;
        }
        const std::string removedStored = storedPathOf(removedContentId).value_or(std::string());
        const std::string keptContentPath = toContentPath(m_stickRoot, keptFilePath);
        int64_t keptId = 0;
        try {
            keptId = contentIdsAt(askConnection(), keptContentPath, ByKeyAlone).front();
        } catch (const OneLibraryRowInTwoSpellings &) {
            return KeptRowInPlus::TwoSpellings;
        } catch (const OneLibraryRowMissing &) {
            return KeptRowInPlus::NotListed;
        }
        if (keptId == removedContentId) {
            return KeptRowInPlus::NoWork;
        }
        const std::string removedFile =
            removedStored.empty() ? std::string() : rekordbox::trackFilePathOnStick(m_stickRoot, removedStored);
        return keptRowOf(keptId, keptContentPath, keptFilePath, removedFile);
    } catch (const std::exception &) {
        return KeptRowInPlus::CannotTell;
    }
}

namespace
{

// Whether the content row exists, read through `db` with a statement of
// type `Statement`: a ReadBackStatement where the read is a read-back
// after a committed write (#161).
template <typename Statement = SqlCipherStatement>
bool rowExists(SqlCipherDb &db, int64_t contentId)
{
    Statement count(db, "SELECT count(*) FROM content WHERE content_id = ?");
    count.bindInt64(1, contentId);
    count.step();
    return count.columnInt64(0) == 1;
}

}  // namespace

void OneLibraryCueWriter::removeTrackByIdReplacingWithFile(int64_t doomedContentId,
                                                           const std::string &survivorFilePath)
{
    checkNotStale();
    const std::string survivorContentPath = toContentPath(m_stickRoot, survivorFilePath);
    int64_t survivorId = 0;
    try {
        survivorId = contentIdsAt(writeConnection(), survivorContentPath, ByKeyAlone).front();
    } catch (const OneLibraryRowMissing &) {
        throw OneLibrarySurvivorMissing("onelibrary: the copy being kept has no content row, path "
                                        + survivorContentPath);
    }
    if (doomedContentId != survivorId) {
        const std::optional<std::string> doomedStored = storedPathOf(doomedContentId);
        refuseKeptRowOfNoFile(survivorId, survivorContentPath, survivorFilePath,
                              doomedStored && !doomedStored->empty()
                                  ? rekordbox::trackFilePathOnStick(m_stickRoot, *doomedStored)
                                  : std::string());
    }
    removeTrackByIdReplacingWith(doomedContentId, survivorId);
}

void OneLibraryCueWriter::removeTrackByIdReplacingWith(int64_t doomedContentId, int64_t survivorContentId)
{
    checkNotStale();
    if (doomedContentId == survivorContentId) {
        throw OneLibrarySameRow("onelibrary: refusing to replace content row id=" + std::to_string(doomedContentId)
                                + " with itself");
    }

    SqlCipherDb &db = writeConnection();
    if (!rowExists(db, doomedContentId)) {
        throw OneLibraryRowMissing("onelibrary: no content row id=" + std::to_string(doomedContentId));
    }
    if (!rowExists(db, survivorContentId)) {
        // The row to remove is there and the one to put its playlists on
        // is not: the same question the path lookup above answers with
        // its own type, and for the same reason. A caller reading "not
        // listed" as a non-event must not swallow this one.
        throw OneLibrarySurvivorMissing("onelibrary: no content row id=" + std::to_string(survivorContentId)
                                        + " to replace with");
    }
    m_rowsByPathKey.reset();
    {
        db.exec("BEGIN IMMEDIATE;");
        try {
            {
                SqlCipherStatement delBank(db,
                                            "DELETE FROM hotCueBankList_cue WHERE cue_id IN "
                                            "(SELECT cue_id FROM cue WHERE content_id = ?)");
                delBank.bindInt64(1, doomedContentId);
                delBank.run();
            }
            {
                SqlCipherStatement delCue(db, "DELETE FROM cue WHERE content_id = ?");
                delCue.bindInt64(1, doomedContentId);
                delCue.run();
            }
            {
                // Reassign the doomed row's playlist memberships onto the
                // survivor first (matches PdbRowWriter::
                // reassignPlaylistMemberships()'s own dedup rule exactly):
                // a playlist the survivor is already in is left alone --
                // its doomed-side entry is just dropped below, not turned
                // into a second row for the same (playlist, survivor)
                // pair. Everything else genuinely moves.
                SqlCipherStatement reassign(db,
                                             "UPDATE playlist_content SET content_id = ? WHERE content_id = ? "
                                             "AND playlist_id NOT IN "
                                             "(SELECT playlist_id FROM playlist_content WHERE content_id = ?)");
                reassign.bindInt64(1, survivorContentId);
                reassign.bindInt64(2, doomedContentId);
                reassign.bindInt64(3, survivorContentId);
                reassign.run();
            }
            {
                // Whatever's left under doomedContentId at this point is exactly
                // the memberships the UPDATE above skipped (survivor
                // already had them) -- safe to drop outright now.
                SqlCipherStatement delPlaylist(db, "DELETE FROM playlist_content WHERE content_id = ?");
                delPlaylist.bindInt64(1, doomedContentId);
                delPlaylist.run();
            }
            dropOtherReferences(db, doomedContentId, survivorContentId);
            {
                SqlCipherStatement delContent(db, "DELETE FROM content WHERE content_id = ?");
                delContent.bindInt64(1, doomedContentId);
                delContent.run();
            }
            restateNumberOfContents(db);
            db.exec("COMMIT;");
        } catch (...) {
            try {
                db.exec("ROLLBACK;");
            } catch (...) {
            }
            throw;
        }
    }

    // Correctness verification: re-open fresh and confirm the doomed row
    // is gone AND the survivor's own row still exists (a broken
    // survivor-lookup above would otherwise silently produce a no-op
    // reassignment followed by a real deletion, losing memberships
    // instead of moving them). By id, never by path: a path can name
    // more than one row, and counting by it failed a removal that had
    // worked.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        if (rowExists<ReadBackStatement>(verifyDb, doomedContentId)) {
            throw std::runtime_error("onelibrary: post-removal verification failed, content row still present");
        }
        if (!rowExists<ReadBackStatement>(verifyDb, survivorContentId)) {
            throw std::runtime_error("onelibrary: post-removal verification failed, survivor content row missing");
        }
    });

    refreshStalenessBaseline();
}

namespace
{

// The playlist (not folder) at a full path, walking parents the way the
// reader builds names. Nothing when no playlist has that path. The
// statement type is ReadBackStatement where the read is a read-back after
// a committed write (#161).
template <typename Statement = SqlCipherStatement>
std::optional<int64_t> playlistIdAtPath(SqlCipherDb &db, const std::string &path)
{
    struct Node
    {
        std::string name;
        int64_t parent = 0;
        int attribute = 0;
    };
    std::map<int64_t, Node> nodes;
    {
        Statement read(db, "SELECT playlist_id, name, playlist_id_parent, attribute FROM playlist");
        while (read.step()) {
            nodes[read.columnInt64(0)] = Node{read.columnText(1), read.columnInt64(2),
                                              static_cast<int>(read.columnInt64(3))};
        }
    }
    for (const auto &[id, node] : nodes) {
        std::vector<std::string> parts;
        int64_t current = id;
        for (int guard = 0; current != 0 && guard < 64; ++guard) {
            const auto it = nodes.find(current);
            if (it == nodes.end()) {
                break;
            }
            parts.push_back(it->second.name);
            current = it->second.parent;
        }
        std::string spelled;
        for (auto part = parts.rbegin(); part != parts.rend(); ++part) {
            spelled += (spelled.empty() ? "" : "/") + *part;
        }
        if (spelled == path) {
            return id;
        }
    }
    return std::nullopt;
}

// The node these titles name, found level by level by its parent and its
// title, never by a spelled path: a title may hold a "/" (#324). Nothing
// when a level has no node of that title; std::invalid_argument when one
// has two, since which one is meant cannot be told.
std::optional<int64_t> playlistIdAtTitles(SqlCipherDb &db, const std::vector<std::string> &titles)
{
    std::vector<std::tuple<int64_t, std::string, int64_t>> nodes;
    {
        SqlCipherStatement read(db, "SELECT playlist_id, name, playlist_id_parent FROM playlist");
        while (read.step()) {
            nodes.emplace_back(read.columnInt64(0), read.columnText(1), read.columnInt64(2));
        }
    }
    int64_t current = 0;
    for (const std::string &title : titles) {
        std::optional<int64_t> found;
        for (const auto &[id, name, parent] : nodes) {
            if (parent == current && name == title) {
                if (found) {
                    throw std::invalid_argument("onelibrary: two playlists are called \"" + title
                                                + "\" in one folder; refusing to guess which is meant");
                }
                found = id;
            }
        }
        if (!found) {
            return std::nullopt;
        }
        current = *found;
    }
    return current;
}

template <typename Statement = SqlCipherStatement>
int64_t membershipRows(SqlCipherDb &db, int64_t playlistId, const std::vector<int64_t> &contentIds)
{
    int64_t rows = 0;
    for (const int64_t contentId : contentIds) {
        Statement count(db, "SELECT count(*) FROM playlist_content WHERE playlist_id = ? AND content_id = ?");
        count.bindInt64(1, playlistId);
        count.bindInt64(2, contentId);
        count.step();
        rows += count.columnInt64(0);
    }
    return rows;
}

// sequenceNo 1, 2, 3... in the playlist's current order, as rekordbox
// leaves a playlist after taking an entry out. A row that has its number
// already is not written.
void renumberPlaylistContent(SqlCipherDb &db, int64_t playlistId)
{
    std::vector<std::pair<int64_t, int64_t>> wrong;  // rowid, its number
    {
        SqlCipherStatement read(db, "SELECT rowid, sequenceNo FROM playlist_content WHERE playlist_id = ? ORDER BY sequenceNo, rowid");
        read.bindInt64(1, playlistId);
        for (int64_t number = 1; read.step(); ++number) {
            if (read.columnIsNull(1) || read.columnInt64(1) != number) {
                wrong.emplace_back(read.columnInt64(0), number);
            }
        }
    }
    for (const auto &[rowid, number] : wrong) {
        SqlCipherStatement update(db, "UPDATE playlist_content SET sequenceNo = ? WHERE rowid = ?");
        update.bindInt64(1, number);
        update.bindInt64(2, rowid);
        update.run();
    }
}

// One level of the tree in the order given, sequenceNo from 0.
void numberPlaylistLevel(SqlCipherDb &db, const std::vector<int64_t> &ids)
{
    for (size_t i = 0; i < ids.size(); ++i) {
        SqlCipherStatement update(db, "UPDATE playlist SET sequenceNo = ? WHERE playlist_id = ?");
        update.bindInt64(1, static_cast<int64_t>(i));
        update.bindInt64(2, ids[i]);
        update.run();
    }
}

struct PlaylistRow
{
    int64_t id = 0;
    int64_t parentId = 0;
    int64_t sequenceNo = 0;
    bool isFolder = false;
    std::string name;
};

std::vector<PlaylistRow> playlistRows(SqlCipherDb &db)
{
    std::vector<PlaylistRow> rows;
    SqlCipherStatement read(db, "SELECT playlist_id, coalesce(playlist_id_parent, 0), coalesce(sequenceNo, 0), "
                                "coalesce(attribute, 0), coalesce(name, '') FROM playlist ORDER BY playlist_id_parent, sequenceNo, playlist_id");
    while (read.step()) {
        rows.push_back({read.columnInt64(0), read.columnInt64(1), read.columnInt64(2), read.columnInt64(3) == 1, read.columnText(4)});
    }
    return rows;
}

std::vector<int64_t> levelIds(const std::vector<PlaylistRow> &rows, int64_t parentId)
{
    std::vector<int64_t> ids;
    for (const auto &r : rows) {
        if (r.parentId == parentId) {
            ids.push_back(r.id);
        }
    }
    return ids;
}

template <typename Statement = SqlCipherStatement>
std::vector<int64_t> contentOrder(SqlCipherDb &db, int64_t playlistId)
{
    std::vector<int64_t> ids;
    Statement read(db, "SELECT content_id FROM playlist_content WHERE playlist_id = ? ORDER BY sequenceNo, rowid");
    read.bindInt64(1, playlistId);
    while (read.step()) {
        ids.push_back(read.columnInt64(0));
    }
    return ids;
}

}  // namespace

bool OneLibraryCueWriter::addToPlaylist(const std::string &playlistPath, const std::string &filePath)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto playlistId = playlistIdAtPath(db, playlistPath);
    if (!playlistId) {
        throw std::runtime_error("onelibrary: no playlist \"" + playlistPath + "\"");
    }
    // Two playlists spelling one path: which one is meant is not known,
    // so neither is touched (#325).
    if (const int n = playlistCountAtPath(playlistPath); n > 1) {
        throw std::runtime_error("onelibrary: " + std::to_string(n) + " playlists or folders have the path \"" + playlistPath
                                 + "\", so none was changed. Rename one of them first.");
    }
    return appendToPlaylist(*playlistId, filePath);
}

bool OneLibraryCueWriter::addToPlaylistById(int64_t playlistId, const std::string &filePath)
{
    checkNotStale();
    return appendToPlaylist(playlistId, filePath);
}

bool OneLibraryCueWriter::appendToPlaylist(int64_t playlistId, const std::string &filePath)
{
    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();
    {
        // A folder takes no tracks, whichever way the caller found it (#361).
        SqlCipherStatement there(db, "SELECT attribute, coalesce(name, '') FROM playlist WHERE playlist_id = ?");
        there.bindInt64(1, playlistId);
        if (!there.step()) {
            throw std::runtime_error("onelibrary: no playlist " + std::to_string(playlistId));
        }
        if (there.columnInt64(0) == 1) {
            throw std::runtime_error("onelibrary: \"" + there.columnText(1) + "\" is a folder, so no track was added to it");
        }
    }
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);
    if (contentIds.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row lists " + filePath);
    }
    if (membershipRows(db, playlistId, contentIds) > 0) {
        return false;
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        int64_t next = 1;
        {
            SqlCipherStatement last(db, "SELECT coalesce(max(sequenceNo), 0) FROM playlist_content WHERE playlist_id = ?");
            last.bindInt64(1, playlistId);
            last.step();
            next = last.columnInt64(0) + 1;
        }
        SqlCipherStatement insert(db, "INSERT INTO playlist_content (playlist_id, content_id, sequenceNo) VALUES (?, ?, ?)");
        insert.bindInt64(1, playlistId);
        insert.bindInt64(2, contentIds.front());
        insert.bindInt64(3, next);
        insert.run();
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        if (membershipRows<ReadBackStatement>(readBackConnection(), playlistId, contentIds) == 0) {
            throw std::runtime_error("onelibrary: post-write verification failed, " + filePath + " is not in playlist "
                                     + std::to_string(playlistId));
        }
    });
    refreshStalenessBaseline();
    return true;
}

bool OneLibraryCueWriter::removeFromPlaylist(const std::string &playlistPath, const std::string &filePath)
{
    checkNotStale();
    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();
    const auto playlistId = playlistIdAtPath(db, playlistPath);
    if (!playlistId) {
        throw std::runtime_error("onelibrary: no playlist \"" + playlistPath + "\"");
    }
    // Two playlists spelling one path: which one is meant is not known,
    // so neither is touched (#325).
    if (const int n = playlistCountAtPath(playlistPath); n > 1) {
        throw std::runtime_error("onelibrary: " + std::to_string(n) + " playlists or folders have the path \"" + playlistPath
                                 + "\", so none was changed. Rename one of them first.");
    }
    return takeFromPlaylist(*playlistId, contentPath, filePath, playlistPath);
}

bool OneLibraryCueWriter::removeFromPlaylistById(int64_t playlistId, const std::string &filePath)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    SqlCipherStatement there(db, "SELECT coalesce(name, '') FROM playlist WHERE playlist_id = ?");
    there.bindInt64(1, playlistId);
    if (!there.step()) {
        throw std::runtime_error("onelibrary: no playlist " + std::to_string(playlistId));
    }
    const std::string name = there.columnText(0);
    return takeFromPlaylist(playlistId, toContentPath(m_stickRoot, filePath), filePath, name);
}

bool OneLibraryCueWriter::takeFromPlaylist(int64_t playlistIdValue, const std::string &contentPath,
                                           const std::string &filePath, const std::string &playlistPath)
{
    SqlCipherDb &db = writeConnection();
    const std::optional<int64_t> playlistId = playlistIdValue;
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);
    if (contentIds.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row lists " + filePath);
    }
    if (membershipRows(db, *playlistId, contentIds) == 0) {
        return false;
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        for (const int64_t contentId : contentIds) {
            SqlCipherStatement del(db, "DELETE FROM playlist_content WHERE playlist_id = ? AND content_id = ?");
            del.bindInt64(1, *playlistId);
            del.bindInt64(2, contentId);
            del.run();
        }
        renumberPlaylistContent(db, *playlistId);
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        if (membershipRows<ReadBackStatement>(readBackConnection(), *playlistId, contentIds) != 0) {
            throw std::runtime_error("onelibrary: post-write verification failed, " + filePath + " is still in \""
                                     + playlistPath + "\"");
        }
    });
    refreshStalenessBaseline();
    return true;
}

std::pair<int, int> OneLibraryCueWriter::moveFolderTracksTo(const std::string &folderPath, int64_t playlistId,
                                                            const std::vector<std::string> &dropFilePaths)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto folderId = playlistIdAtPath(db, folderPath);
    if (!folderId) {
        return {0, 0};
    }
    if (const int n = playlistCountAtPath(folderPath); n > 1) {
        throw std::runtime_error("onelibrary: " + std::to_string(n) + " playlists or folders have the path \"" + folderPath
                                 + "\", so none was changed. Rename one of them in rekordbox, then export again.");
    }
    const auto isFolder = [&](int64_t id) {
        SqlCipherStatement there(db, "SELECT attribute FROM playlist WHERE playlist_id = ?");
        there.bindInt64(1, id);
        if (!there.step()) {
            throw std::runtime_error("onelibrary: no playlist " + std::to_string(id));
        }
        return there.columnInt64(0) == 1;
    };
    if (!isFolder(*folderId)) {
        return {0, 0};
    }
    if (isFolder(playlistId)) {
        throw std::runtime_error("onelibrary: the tracks of \"" + folderPath + "\" cannot go into a folder");
    }
    std::vector<int64_t> listed;
    {
        SqlCipherStatement rows(db, "SELECT content_id FROM playlist_content WHERE playlist_id = ? ORDER BY sequenceNo");
        rows.bindInt64(1, *folderId);
        while (rows.step()) {
            listed.push_back(rows.columnInt64(0));
        }
    }
    if (listed.empty()) {
        return {0, 0};
    }
    std::set<int64_t> drop;
    for (const std::string &file : dropFilePaths) {
        for (const int64_t id : contentIdsOfFile(db, toContentPath(m_stickRoot, file))) {
            drop.insert(id);
        }
    }
    int moved = 0;
    int dropped = 0;
    db.exec("BEGIN IMMEDIATE;");
    try {
        int64_t next = 1;
        {
            SqlCipherStatement last(db, "SELECT coalesce(max(sequenceNo), 0) FROM playlist_content WHERE playlist_id = ?");
            last.bindInt64(1, playlistId);
            last.step();
            next = last.columnInt64(0) + 1;
        }
        for (const int64_t contentId : listed) {
            // A row the playlist already holds is only taken off the
            // folder: no track left the playlist, so it is not counted.
            if (drop.count(contentId) > 0) {
                ++dropped;
                continue;
            }
            if (membershipRows(db, playlistId, {contentId}) > 0) {
                continue;
            }
            SqlCipherStatement insert(db, "INSERT INTO playlist_content (playlist_id, content_id, sequenceNo) VALUES (?, ?, ?)");
            insert.bindInt64(1, playlistId);
            insert.bindInt64(2, contentId);
            insert.bindInt64(3, next++);
            insert.run();
            ++moved;
        }
        SqlCipherStatement del(db, "DELETE FROM playlist_content WHERE playlist_id = ?");
        del.bindInt64(1, *folderId);
        del.run();
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        ReadBackStatement left(readBackConnection(), "SELECT count(*) FROM playlist_content WHERE playlist_id = ?");
        left.bindInt64(1, *folderId);
        left.step();
        if (left.columnInt64(0) != 0) {
            throw std::runtime_error("onelibrary: post-write verification failed, \"" + folderPath
                                     + "\" still lists tracks");
        }
    });
    refreshStalenessBaseline();
    return {moved, dropped};
}

std::vector<OneLibraryCueWriter::PlaylistNode> OneLibraryCueWriter::playlistTree()
{
    std::vector<PlaylistNode> nodes;
    for (const auto &r : playlistRows(verifyConnection())) {
        nodes.push_back({r.id, r.parentId, r.sequenceNo, r.isFolder, r.name});
    }
    return nodes;
}

namespace
{

// Every playlist's and folder's path ("Folder/List"), one per row, so a
// path two rows spell is there twice.
std::vector<std::string> spelledPlaylistPaths(const std::vector<PlaylistRow> &rows)
{
    std::map<int64_t, const PlaylistRow *> byId;
    for (const auto &r : rows) {
        byId[r.id] = &r;
    }
    std::vector<std::string> paths;
    for (const auto &r : rows) {
        std::string spelled = r.name;
        int guard = 0;
        for (int64_t p = r.parentId; p != 0 && byId.count(p) && guard < 64; p = byId.at(p)->parentId, ++guard) {
            spelled = byId.at(p)->name + "/" + spelled;
        }
        paths.push_back(std::move(spelled));
    }
    return paths;
}

// Where each node spelling `path` lies, for a refusal that names them:
// '"C / D" at the top level and " D" in "C "'.
std::string whereEachSpells(const std::vector<PlaylistRow> &rows, const std::string &path)
{
    std::map<int64_t, const PlaylistRow *> byId;
    for (const auto &r : rows) {
        byId[r.id] = &r;
    }
    const auto paths = spelledPlaylistPaths(rows);
    std::vector<std::string> places;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (paths[i] != path) {
            continue;
        }
        std::vector<std::string> folders;
        int guard = 0;
        for (int64_t p = rows[i].parentId; p != 0 && byId.count(p) && guard < 64; p = byId.at(p)->parentId, ++guard) {
            folders.insert(folders.begin(), byId.at(p)->name);
        }
        const auto folder = domain::PlaylistPath::of(folders);
        places.push_back("\"" + rows[i].name + "\" "
                         + (folders.empty() ? std::string("at the top level")
                                            : "in \"" + (folder ? folder->shown() : std::string("an unnamed folder")) + "\""));
    }
    std::string joined;
    for (size_t i = 0; i < places.size(); ++i) {
        joined += (i == 0 ? "" : i + 1 == places.size() ? " and " : ", ") + places[i];
    }
    return joined;
}

}  // namespace

int OneLibraryCueWriter::playlistCountAtPath(const std::string &path)
{
    const auto paths = spelledPlaylistPaths(playlistRows(verifyConnection()));
    return static_cast<int>(std::count(paths.begin(), paths.end(), path));
}

std::vector<std::string> oneLibraryPlaylistPaths(const std::string &pioneerRoot)
{
    // From a copy (#110): a read-only open of the stick's WAL-mode
    // exportLibrary.db writes its -shm, and a writer's verify connection
    // leaves it behind when nothing is written.
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    return spelledPlaylistPaths(playlistRows(opened));
}

std::vector<OneLibraryCueWriter::PlaylistNode> oneLibraryPlaylistTree(const std::string &pioneerRoot)
{
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    std::vector<OneLibraryCueWriter::PlaylistNode> nodes;
    for (const auto &r : playlistRows(opened)) {
        nodes.push_back({r.id, r.parentId, r.sequenceNo, r.isFolder, r.name});
    }
    return nodes;
}

OneLibraryFileReferences oneLibraryFileReferences(const std::string &pioneerRoot)
{
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    OneLibraryFileReferences references;
    bool hasAnalysisColumn = false;
    {
        SqlCipherStatement columns(opened, "PRAGMA table_info(content)");
        while (columns.step()) {
            hasAnalysisColumn = hasAnalysisColumn || columns.columnText(1) == "analysisDataFilePath";
        }
    }
    if (!hasAnalysisColumn) {
        throw std::runtime_error("exportLibrary.db has no analysisDataFilePath column");
    }
    {
        SqlCipherStatement analysis(opened, "SELECT analysisDataFilePath FROM content WHERE analysisDataFilePath IS NOT NULL");
        while (analysis.step()) {
            references.analysisPaths.push_back(analysis.columnText(0));
        }
    }
    {
        SqlCipherStatement images(opened, "SELECT path FROM image WHERE path IS NOT NULL");
        while (images.step()) {
            references.imagePaths.push_back(images.columnText(0));
        }
    }
    return references;
}

std::map<std::int64_t, std::string> oneLibraryAnalysisPaths(const std::string &pioneerRoot)
{
    const StickDatabaseRead read = oneLibraryDatabaseRead(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb opened(lib, read.pathUtf8(), /*readOnly=*/true);
    opened.exec(oneLibraryKeyPragma(read.pathUtf8()));
    std::map<std::int64_t, std::string> paths;
    bool hasColumn = false;
    {
        SqlCipherStatement columns(opened, "PRAGMA table_info(content)");
        while (columns.step()) {
            hasColumn = hasColumn || columns.columnText(1) == "analysisDataFilePath";
        }
    }
    if (!hasColumn) {
        return paths;
    }
    SqlCipherStatement scan(opened, "SELECT content_id, analysisDataFilePath FROM content WHERE analysisDataFilePath IS NOT NULL");
    while (scan.step()) {
        std::string path = scan.columnText(1);
        if (!path.empty()) {
            paths.emplace(scan.columnInt64(0), std::move(path));
        }
    }
    return paths;
}

std::vector<std::pair<int64_t, int64_t>> OneLibraryCueWriter::playlistContent(const std::string &playlistPath)
{
    SqlCipherDb &db = verifyConnection();
    const auto id = playlistIdAtPath(db, playlistPath);
    if (!id) {
        throw std::runtime_error("onelibrary: no playlist \"" + playlistPath + "\"");
    }
    return playlistContentById(*id);
}

std::vector<std::pair<int64_t, int64_t>> OneLibraryCueWriter::playlistContentById(int64_t playlistId)
{
    SqlCipherDb &db = verifyConnection();
    std::vector<std::pair<int64_t, int64_t>> rows;
    SqlCipherStatement read(db, "SELECT content_id, sequenceNo FROM playlist_content WHERE playlist_id = ? ORDER BY sequenceNo, rowid");
    read.bindInt64(1, playlistId);
    while (read.step()) {
        rows.emplace_back(read.columnInt64(0), read.columnInt64(1));
    }
    return rows;
}

bool OneLibraryCueWriter::isInAnyPlaylist(const std::string &filePath)
{
    return isAnyInPlaylist(contentIdsOfFile(verifyConnection(), toContentPath(m_stickRoot, filePath)));
}

bool OneLibraryCueWriter::isAnyInPlaylist(const std::vector<int64_t> &contentIds)
{
    SqlCipherDb &db = verifyConnection();
    for (const int64_t contentId : contentIds) {
        SqlCipherStatement count(db, "SELECT count(*) FROM playlist_content WHERE content_id = ?");
        count.bindInt64(1, contentId);
        count.step();
        if (count.columnInt64(0) > 0) {
            return true;
        }
    }
    return false;
}

int64_t OneLibraryCueWriter::playlistContentRowsWithoutPlaylist()
{
    SqlCipherStatement count(verifyConnection(),
                             "SELECT count(*) FROM playlist_content WHERE playlist_id NOT IN (SELECT playlist_id FROM playlist)");
    count.step();
    return count.columnInt64(0);
}

namespace
{

// The content columns of the schema rekordbox 7.2.18 writes (dbVersion
// 1000): what addTrack() fills. A table with any other column is a
// schema it has not seen.
constexpr const char *KnownContentColumns[] = {
    "content_id", "title", "titleForSearch", "subtitle", "bpmx100", "length", "trackNo", "discNo",
    "artist_id_artist", "artist_id_remixer", "artist_id_originalArtist", "artist_id_composer",
    "artist_id_lyricist", "album_id", "genre_id", "label_id", "key_id", "color_id", "image_id", "djComment",
    "rating", "releaseYear", "releaseDate", "dateCreated", "dateAdded", "path", "fileName", "fileSize",
    "fileType", "bitrate", "bitDepth", "samplingRate", "isrc", "djPlayCount", "isHotCueAutoLoadOn",
    "isKuvoDeliverStatusOn", "kuvoDeliveryComment", "masterDbId", "masterContentId", "analysisDataFilePath",
    "analysedBits", "contentLink", "hasModified", "cueUpdateCount", "analysisDataUpdateCount",
    "informationUpdateCount",
};

// rekordbox's number for a file's type, by its extension; 0 for one it
// has no number for here. 1, 4, 5 and 12 are read off rekordbox 7.2.18
// exports. 11 (wav) is what the published descriptions of rekordbox's
// databases give (Deep Symmetry's, pyrekordbox's), which have the other
// four as measured; no export at hand holds a wav. An .mp4 has no number
// anyone measured or published for this column, so it has none here.
int contentFileType(const std::string &fileName)
{
    const size_t dot = fileName.rfind('.');
    if (dot == std::string::npos) {
        return 0;
    }
    std::string extension = fileName.substr(dot + 1);
    for (char &ch : extension) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (extension == "mp3") {
        return 1;
    }
    if (extension == "m4a") {
        return 4;
    }
    if (extension == "flac") {
        return 5;
    }
    if (extension == "wav") {
        return 11;
    }
    if (extension == "aif" || extension == "aiff") {
        return 12;
    }
    return 0;
}

// The columns of `table`, as the database names them.
std::set<std::string> columnsOf(SqlCipherDb &db, const std::string &table)
{
    SqlCipherStatement columns(db, "SELECT name FROM pragma_table_info(?)");
    columns.bindText(1, table);
    std::set<std::string> found;
    while (columns.step()) {
        found.insert(columns.columnText(0));
    }
    return found;
}

// Throws unless `table` has exactly the columns `known`: a table with
// one more, one fewer or one renamed is a schema this build has not
// seen, and a row is not added to it on a guess.
void requireColumns(SqlCipherDb &db, const std::string &table, const std::set<std::string> &known)
{
    const std::set<std::string> found = columnsOf(db, table);
    if (found == known) {
        return;
    }
    std::string strange;
    for (const std::string &name : found) {
        if (known.count(name) == 0) {
            strange += (strange.empty() ? " (it has \"" : ", \"") + name + "\"";
        }
    }
    throw std::runtime_error("onelibrary: the " + table + " table is not the one this build knows"
                             + (strange.empty() ? std::string() : strange + ")") + "; not adding a row");
}

// One above the highest content id anything in the database names: the
// content table, and every table that points into it. A removed row's
// id may live on in the player's history, in My Tags or in a playlist
// row something left behind, and a new track given that id would
// inherit them.
int64_t nextContentId(SqlCipherDb &db)
{
    SqlCipherStatement highest(
        db,
        "SELECT max(id) + 1 FROM (SELECT coalesce(max(content_id), 0) AS id FROM content "
        "UNION ALL SELECT coalesce(max(content_id), 0) FROM playlist_content "
        "UNION ALL SELECT coalesce(max(content_id), 0) FROM cue "
        "UNION ALL SELECT coalesce(max(content_id), 0) FROM history_content "
        "UNION ALL SELECT coalesce(max(content_id), 0) FROM myTag_content "
        "UNION ALL SELECT coalesce(max(content_id_1), 0) FROM recommendedLike "
        "UNION ALL SELECT coalesce(max(content_id_2), 0) FROM recommendedLike)");
    if (!highest.step()) {
        throw std::runtime_error("onelibrary: could not read the highest content id");
    }
    return highest.columnInt64(0);
}

int64_t nextId(SqlCipherDb &db, const std::string &table, const std::string &idColumn)
{
    SqlCipherStatement highest(db, "SELECT coalesce(max(" + idColumn + "), 0) + 1 FROM " + table);
    if (!highest.step()) {
        throw std::runtime_error("onelibrary: could not read the highest " + idColumn);
    }
    return highest.columnInt64(0);
}

// The id of the row of a one-name lookup table (artist, genre, label,
// key, image) spelled exactly `name`, made when there is none. nullopt
// for an empty name: the track names no row.
// One lookup row a call made, for taking it out again.
struct MadeRow
{
    std::string table;
    std::string idColumn;
    int64_t id = 0;
};

std::optional<int64_t> lookupRow(SqlCipherDb &db, const std::string &table, const std::string &idColumn,
                                 const std::string &nameColumn, const std::string &name, std::vector<MadeRow> &made)
{
    if (name.empty()) {
        return std::nullopt;
    }
    {
        SqlCipherStatement find(db, "SELECT " + idColumn + " FROM " + table + " WHERE " + nameColumn + " = ? ORDER BY "
                                        + idColumn + " LIMIT 1");
        find.bindText(1, name);
        if (find.step()) {
            return find.columnInt64(0);
        }
    }
    const int64_t id = nextId(db, table, idColumn);
    const bool searchable = table == "artist";
    SqlCipherStatement insert(db, "INSERT INTO " + table + " (" + idColumn + ", " + nameColumn
                                      + (searchable ? ", nameForSearch) VALUES (?, ?, NULL)" : ") VALUES (?, ?)"));
    insert.bindInt64(1, id);
    insert.bindText(2, name);
    insert.run();
    made.push_back({table, idColumn, id});
    return id;
}

// An album is its name with its artist: rekordbox keeps two albums of one
// name apart by artist_id (36 names twice in a 1644-track export, never
// with the same artist).
std::optional<int64_t> albumRow(SqlCipherDb &db, const std::string &name, const std::optional<int64_t> &artistId,
                                std::vector<MadeRow> &made)
{
    if (name.empty()) {
        return std::nullopt;
    }
    {
        SqlCipherStatement find(db, "SELECT album_id FROM album WHERE name = ?1 AND artist_id IS ?2 ORDER BY album_id LIMIT 1");
        find.bindText(1, name);
        if (artistId) {
            find.bindInt64(2, *artistId);
        } else {
            find.bindNull(2);
        }
        if (find.step()) {
            return find.columnInt64(0);
        }
    }
    const int64_t id = nextId(db, "album", "album_id");
    SqlCipherStatement insert(db, "INSERT INTO album (album_id, name, artist_id, image_id, isComplation, nameForSearch) "
                                  "VALUES (?, ?, ?, NULL, 0, NULL)");
    insert.bindInt64(1, id);
    insert.bindText(2, name);
    if (artistId) {
        insert.bindInt64(3, *artistId);
    } else {
        insert.bindNull(3);
    }
    insert.run();
    made.push_back({"album", "album_id", id});
    return id;
}

void bindOptional(SqlCipherStatement &statement, int index, const std::optional<int64_t> &value)
{
    if (value) {
        statement.bindInt64(index, *value);
    } else {
        statement.bindNull(index);
    }
}

}  // namespace

std::string OneLibraryCueWriter::newTrackRefusal(const NewTrack &track)
{
    if (track.title.empty()) {
        return "onelibrary: a track row needs a title";
    }
    if (!domain::isCalendarDate(track.date)) {
        return "onelibrary: \"" + track.date + "\" is not a date as YYYY-MM-DD";
    }
    for (const std::string *text : {&track.title, &track.artist, &track.album, &track.albumArtist, &track.genre, &track.label,
                                    &track.remixer, &track.composer, &track.key, &track.comment, &track.filePath,
                                    &track.analysisDataFilePath, &track.imagePath}) {
        if (!domain::isStorableText(*text)) {
            return "onelibrary: a text of " + track.filePath
                   + " is not UTF-8, or ends in a blank; the caller trims what a tag holds";
        }
    }
    // Not clamped: a number the row cannot hold is the caller's mistake,
    // and a row quietly given 0 for it would say something else.
    if (!(track.bpm >= 0.0) || track.bpm >= 1000.0) {
        return "onelibrary: not a tempo a track row holds";
    }
    if (track.lengthSeconds < 0 || track.trackNumber < 0 || track.discNumber < 0 || track.year < 0 || track.bitrate < 0
        || track.bitDepth < 0 || track.sampleRateHz < 0) {
        return "onelibrary: a negative number for " + track.filePath;
    }
    if (track.fileSizeBytes > static_cast<std::uint64_t>(std::numeric_limits<int64_t>::max())) {
        return "onelibrary: not a file size a track row holds";
    }
    for (const std::string *onStick : {&track.analysisDataFilePath, &track.imagePath}) {
        if (!onStick->empty() && onStick->rfind("/PIONEER/", 0) != 0) {
            return "onelibrary: " + *onStick + " is not a path under the stick's /PIONEER/";
        }
    }
    std::string fileName = track.filePath;
    std::replace(fileName.begin(), fileName.end(), '\\', '/');
    fileName = fileName.substr(fileName.rfind('/') + 1);  // path-ok: the track's file name, from its file path
    if (contentFileType(fileName) == 0) {
        return "onelibrary: no file type known for " + fileName;
    }
    return {};
}

int64_t OneLibraryCueWriter::nextImageId()
{
    checkNotStale();
    return nextId(writeConnection(), "image", "image_id");
}

bool OneLibraryCueWriter::namesAnalysisFile(const std::string &analysisFile)
{
    checkNotStale();
    const std::string wanted = application::normalizedPathKey(analysisFile);
    SqlCipherStatement scan(writeConnection(), "SELECT analysisDataFilePath FROM content");
    while (scan.step()) {
        if (!scan.columnIsNull(0) && application::normalizedPathKey(scan.columnText(0)) == wanted) {
            return true;
        }
    }
    return false;
}

int64_t OneLibraryCueWriter::addTrack(const NewTrack &track)
{
    if (const std::string refusal = newTrackRefusal(track); !refusal.empty()) {
        throw std::invalid_argument(refusal);
    }
    const std::string contentPath = toContentPath(m_stickRoot, track.filePath);
    refuseBesideStick(contentPath, track.filePath);
    {
        std::error_code ec;
        if (!fs::is_regular_file(pathFromUtf8(track.filePath), ec)) {
            throw std::invalid_argument("onelibrary: " + track.filePath + " is not there; a row for it would name nothing");
        }
    }
    const size_t slash = contentPath.rfind('/');  // path-ok: the track's file name, from its content path
    const std::string fileName = slash == std::string::npos ? contentPath : contentPath.substr(slash + 1);
    const int fileType = contentFileType(fileName);
    if (fileType == 0) {
        throw std::invalid_argument("onelibrary: no file type known for " + fileName);
    }
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    {
        // Every row, by the name the stick's filesystem would know the
        // file under. Not contentIdsMatching(): that answers "none" for a
        // file two rows name in two other spellings, which is the right
        // answer to "which row" and the wrong one to "is there a row".
        // A row of that name may still be another file's, both there
        // (#479): asked with folders listed now, since the file was often
        // copied a moment ago and FAT32's folder times do not show it.
        paths::FolderNames folders;
        const auto onStick = [this](const std::string &path) { return rekordbox::trackFilePathOnStick(m_stickRoot, path); };
        const std::string wanted = application::normalizedPathKey(contentPath);
        const std::string wantedAnalysis = application::normalizedPathKey(track.analysisDataFilePath);
        SqlCipherStatement scan(db, "SELECT path, analysisDataFilePath FROM content");
        while (scan.step()) {
            if (!scan.columnIsNull(0)) {
                const std::string path = scan.columnText(0);
                if (path == contentPath || application::normalizedPathKey(path) == wanted) {
                    const std::optional<bool> same = paths::isRowOfFile(onStick(path), onStick(contentPath), folders);
                    if (!same) {
                        throw std::invalid_argument("OneLibrary lists " + path + ", and Seabass cannot tell whether that is "
                                                    + contentPath + " or another file of almost the same name. Rename or "
                                                    "remove one of the two "
                                                    + paths::RenameTwinWhere + ", then add the track again.");
                    }
                    if (*same) {
                        throw std::invalid_argument("onelibrary: a content row already names " + path);
                    }
                }
            }
            if (!track.analysisDataFilePath.empty() && !scan.columnIsNull(1)
                && application::normalizedPathKey(scan.columnText(1)) == wantedAnalysis) {
                // Two rows on one analysis file share its cues: a cue
                // written for either lands on both.
                throw std::invalid_argument("onelibrary: another track's row already names the analysis file "
                                            + track.analysisDataFilePath);
            }
        }
    }
    requireColumns(db, "content", std::set<std::string>(std::begin(KnownContentColumns), std::end(KnownContentColumns)));
    requireColumns(db, "artist", {"artist_id", "name", "nameForSearch"});
    requireColumns(db, "album", {"album_id", "name", "artist_id", "image_id", "isComplation", "nameForSearch"});
    requireColumns(db, "genre", {"genre_id", "name"});
    requireColumns(db, "label", {"label_id", "name"});
    requireColumns(db, "key", {"key_id", "name"});
    requireColumns(db, "image", {"image_id", "path"});
    // The library's count of its tracks: one row, holding a number.
    int64_t countBefore = 0;
    {
        SqlCipherStatement count(db, "SELECT count(*), count(numberOfContents), max(numberOfContents) FROM property");
        if (!count.step() || count.columnInt64(0) != 1 || count.columnInt64(1) != 1) {
            throw std::runtime_error("onelibrary: the property table does not hold its one row with a track count; "
                                     "not adding a row");
        }
        countBefore = count.columnInt64(2);
    }

    int64_t id = 0;
    std::vector<MadeRow> made;
    db.exec("BEGIN IMMEDIATE;");
    try {
        const std::optional<int64_t> artist = lookupRow(db, "artist", "artist_id", "name", track.artist, made);
        const std::optional<int64_t> remixer = lookupRow(db, "artist", "artist_id", "name", track.remixer, made);
        const std::optional<int64_t> composer = lookupRow(db, "artist", "artist_id", "name", track.composer, made);
        const std::optional<int64_t> albumArtist = lookupRow(db, "artist", "artist_id", "name", track.albumArtist, made);
        const std::optional<int64_t> album = albumRow(db, track.album, albumArtist, made);
        const std::optional<int64_t> genre = lookupRow(db, "genre", "genre_id", "name", track.genre, made);
        const std::optional<int64_t> label = lookupRow(db, "label", "label_id", "name", track.label, made);
        const std::optional<int64_t> key = lookupRow(db, "key", "key_id", "name", track.key, made);
        const std::optional<int64_t> image = lookupRow(db, "image", "image_id", "path", track.imagePath, made);
        id = nextContentId(db);
        m_rowsByPathKey.reset();

        SqlCipherStatement insert(
            db,
            "INSERT INTO content (content_id, title, titleForSearch, subtitle, bpmx100, length, trackNo, discNo, "
            "artist_id_artist, artist_id_remixer, artist_id_originalArtist, artist_id_composer, artist_id_lyricist, "
            "album_id, genre_id, label_id, key_id, color_id, image_id, djComment, rating, releaseYear, releaseDate, "
            "dateCreated, dateAdded, path, fileName, fileSize, fileType, bitrate, bitDepth, samplingRate, isrc, "
            "djPlayCount, isHotCueAutoLoadOn, isKuvoDeliverStatusOn, kuvoDeliveryComment, masterDbId, "
            "masterContentId, analysisDataFilePath, analysedBits, contentLink, hasModified, cueUpdateCount, "
            "analysisDataUpdateCount, informationUpdateCount) VALUES ("
            "?1, ?2, NULL, '', ?3, ?4, ?5, ?6, ?7, ?8, NULL, ?9, 0, ?10, ?11, ?12, ?13, 0, ?14, ?15, 0, ?16, '', "
            "?17, ?17, ?18, ?19, ?20, ?21, ?22, ?23, ?24, '', 0, 1, 1, '', 0, 0, ?25, "
            "CASE WHEN ?25 = '' THEN 0 ELSE 41 END, 0, 0, NULL, NULL, NULL)");
        insert.bindInt64(1, id);
        insert.bindText(2, track.title);
        insert.bindInt64(3, static_cast<int64_t>(track.bpm * 100.0 + 0.5));
        insert.bindInt64(4, track.lengthSeconds);
        insert.bindInt64(5, track.trackNumber);
        insert.bindInt64(6, track.discNumber);
        bindOptional(insert, 7, artist);
        bindOptional(insert, 8, remixer);
        bindOptional(insert, 9, composer);
        bindOptional(insert, 10, album);
        bindOptional(insert, 11, genre);
        bindOptional(insert, 12, label);
        bindOptional(insert, 13, key);
        bindOptional(insert, 14, image);
        insert.bindText(15, track.comment);
        insert.bindInt64(16, track.year);
        insert.bindText(17, track.date);
        insert.bindText(18, contentPath);
        insert.bindText(19, fileName);
        insert.bindInt64(20, static_cast<int64_t>(track.fileSizeBytes));
        insert.bindInt64(21, fileType);
        insert.bindInt64(22, track.bitrate);
        insert.bindInt64(23, track.bitDepth);
        insert.bindInt64(24, track.sampleRateHz);
        insert.bindText(25, track.analysisDataFilePath);
        insert.run();
        db.exec("UPDATE property SET numberOfContents = numberOfContents + 1;");
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Everything this call bound, read back through the other connection
    // as text, with the names the ids lead to.
    const std::vector<std::string> written = {
        track.title,
        contentPath,
        fileName,
        std::to_string(static_cast<int64_t>(track.bpm * 100.0 + 0.5)),
        std::to_string(track.lengthSeconds),
        std::to_string(track.trackNumber),
        std::to_string(track.discNumber),
        std::to_string(track.year),
        track.comment,
        track.date,
        track.date,
        std::to_string(track.fileSizeBytes),
        std::to_string(fileType),
        std::to_string(track.bitrate),
        std::to_string(track.bitDepth),
        std::to_string(track.sampleRateHz),
        track.analysisDataFilePath,
        track.artist,
        track.remixer,
        track.composer,
        track.album,
        track.album.empty() ? std::string() : track.albumArtist,
        track.genre,
        track.label,
        track.key,
        track.imagePath,
        std::to_string(countBefore + 1),
    };
    bool asWritten = false;
    const bool readBackMade = runReadBack([&] {
        ReadBackStatement readBack(
            readBackConnection(),
            "SELECT c.title, c.path, c.fileName, c.bpmx100, c.length, c.trackNo, c.discNo, c.releaseYear, c.djComment, "
            "c.dateCreated, c.dateAdded, c.fileSize, c.fileType, c.bitrate, c.bitDepth, c.samplingRate, "
            "c.analysisDataFilePath, coalesce(a.name, ''), coalesce(r.name, ''), coalesce(co.name, ''), "
            "coalesce(al.name, ''), coalesce(aa.name, ''), coalesce(g.name, ''), coalesce(l.name, ''), "
            "coalesce(k.name, ''), coalesce(i.path, ''), (SELECT numberOfContents FROM property) FROM content c "
            "LEFT JOIN artist a ON a.artist_id = c.artist_id_artist LEFT JOIN artist r ON r.artist_id = c.artist_id_remixer "
            "LEFT JOIN artist co ON co.artist_id = c.artist_id_composer LEFT JOIN album al ON al.album_id = c.album_id "
            "LEFT JOIN artist aa ON aa.artist_id = al.artist_id LEFT JOIN genre g ON g.genre_id = c.genre_id "
            "LEFT JOIN label l ON l.label_id = c.label_id LEFT JOIN key k ON k.key_id = c.key_id "
            "LEFT JOIN image i ON i.image_id = c.image_id WHERE c.content_id = ?");
        readBack.bindInt64(1, id);
        asWritten = readBack.step();
        for (size_t i = 0; asWritten && i < written.size(); ++i) {
            asWritten = readBack.columnText(static_cast<int>(i)) == written[i];
        }
    });
    // An unmade read-back is not a mismatch: the row stays, "written,
    // could not be checked" (#161).
    if (readBackMade && !asWritten) {
        // Not left for a player to find: the row goes again, the count
        // with it, and the lookup rows this call made, newest first (an
        // album before the artist it names). Nothing else names those:
        // they did not exist before this call.
        std::string undone = "; the row was taken out again";
        try {
            db.exec("BEGIN IMMEDIATE;");
            m_rowsByPathKey.reset();
            SqlCipherStatement remove(db, "DELETE FROM content WHERE content_id = ?");
            remove.bindInt64(1, id);
            remove.run();
            for (auto row = made.rbegin(); row != made.rend(); ++row) {
                SqlCipherStatement removeLookup(db, "DELETE FROM " + row->table + " WHERE " + row->idColumn + " = ?");
                removeLookup.bindInt64(1, row->id);
                removeLookup.run();
            }
            SqlCipherStatement count(db, "UPDATE property SET numberOfContents = ?");
            count.bindInt64(1, countBefore);
            count.run();
            db.exec("COMMIT;");
            refreshStalenessBaseline();
        } catch (const std::exception &e) {
            try {
                db.exec("ROLLBACK;");
            } catch (...) {
            }
            undone = std::string("; and taking the row out again failed: ") + e.what();
        }
        throw std::runtime_error("onelibrary: post-write verification failed, the row for " + contentPath
                                 + " is not as written" + undone);
    }
    refreshStalenessBaseline();
    return id;
}

int64_t OneLibraryCueWriter::createPlaylist(const std::string &parentPath, const std::string &name, bool isFolder,
                                            std::optional<size_t> position)
{
    if (name.empty() || name.find('/') != std::string::npos) {  // path-ok: refuses a title with a slash, never cuts one
        throw std::invalid_argument("onelibrary: a playlist name must be non-empty and hold no '/'");
    }
    checkNotStale();
    int64_t parentId = 0;
    if (!parentPath.empty()) {
        SqlCipherDb &db = writeConnection();
        const auto parent = playlistIdAtPath(db, parentPath);
        if (!parent) {
            throw std::invalid_argument("onelibrary: no folder \"" + parentPath + "\"");
        }
        parentId = *parent;
    }
    return createPlaylistUnder(parentId, name, isFolder, position);
}

int64_t OneLibraryCueWriter::createPlaylist(const domain::PlaylistPath &path, bool isFolder,
                                            std::optional<size_t> position)
{
    checkNotStale();
    const auto &titles = path.titles();
    int64_t parentId = 0;
    if (titles.size() > 1) {
        const std::vector<std::string> folder(titles.begin(), titles.end() - 1);
        const auto parent = playlistIdAtTitles(writeConnection(), folder);
        if (!parent) {
            throw std::invalid_argument("onelibrary: no folder \"" + domain::PlaylistPath::of(folder)->shown() + "\"");
        }
        parentId = *parent;
    }
    return createPlaylistUnder(parentId, titles.back(), isFolder, position);
}

int64_t OneLibraryCueWriter::createPlaylistUnder(int64_t parentId, const std::string &title, bool isFolder,
                                                 std::optional<size_t> position)
{
    if (title.empty()) {
        throw std::invalid_argument("onelibrary: a playlist title must be non-empty");
    }
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto rows = playlistRows(db);
    if (parentId != 0) {
        const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto &r) { return r.id == parentId; });
        if (row == rows.end() || !row->isFolder) {
            throw std::invalid_argument("onelibrary: playlist " + std::to_string(parentId) + " is no folder");
        }
    }
    for (const auto &r : rows) {
        if (r.parentId == parentId && r.name == title) {
            throw std::invalid_argument("onelibrary: \"" + title + "\" is already there");
        }
    }
    int64_t id = 1;
    for (const auto &r : rows) {
        id = std::max(id, r.id + 1);
    }
    std::vector<int64_t> level = levelIds(rows, parentId);
    level.insert(level.begin() + static_cast<std::ptrdiff_t>(std::min(position.value_or(level.size()), level.size())), id);
    db.exec("BEGIN IMMEDIATE;");
    try {
        SqlCipherStatement insert(db, "INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) "
                                      "VALUES (?, 0, ?, NULL, ?, ?)");
        insert.bindInt64(1, id);
        insert.bindText(2, title);
        insert.bindInt64(3, isFolder ? 1 : 0);
        insert.bindInt64(4, parentId);
        insert.run();
        numberPlaylistLevel(db, level);
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        // By the new row's id, not by a spelled path: a folder whose name
        // holds a "/" makes that spelling ambiguous, and another node can
        // spell it too (#317).
        ReadBackStatement check(readBackConnection(),
                                "SELECT name, playlist_id_parent, attribute FROM playlist WHERE playlist_id = ?");
        check.bindInt64(1, id);
        if (!check.step() || check.columnText(0) != title || check.columnInt64(1) != parentId
            || static_cast<int>(check.columnInt64(2)) != (isFolder ? 1 : 0)) {
            throw std::runtime_error("onelibrary: post-write verification failed, \"" + title + "\" is not there");
        }
    });
    refreshStalenessBaseline();
    return id;
}

bool OneLibraryCueWriter::renamePlaylist(const std::string &path, const std::string &name)
{
    if (name.empty() || name.find('/') != std::string::npos) {  // path-ok: refuses a title with a slash, never cuts one
        throw std::invalid_argument("onelibrary: a playlist name must be non-empty and hold no '/'");
    }
    checkNotStale();
    const auto id = playlistIdAtPath(writeConnection(), path);
    if (!id) {
        throw std::runtime_error("onelibrary: no playlist \"" + path + "\"");
    }
    // Two nodes spelling one path: which one is meant is not known, so
    // neither is renamed (#324, as #325 refuses an add).
    if (const int n = playlistCountAtPath(path); n > 1) {
        throw std::runtime_error("onelibrary: " + std::to_string(n) + " playlists or folders have the path \"" + path + "\" ("
                                 + whereEachSpells(playlistRows(verifyConnection()), path)
                                 + "), so none was renamed. Rename one of them first.");
    }
    return renamePlaylistRow(*id, name, path);
}

bool OneLibraryCueWriter::renamePlaylist(const domain::PlaylistPath &path, const std::string &name)
{
    if (name.empty()) {
        throw std::invalid_argument("onelibrary: a playlist name must be non-empty");
    }
    checkNotStale();
    const auto id = playlistIdAtTitles(writeConnection(), path.titles());
    if (!id) {
        throw std::runtime_error("onelibrary: no playlist \"" + path.shown() + "\"");
    }
    return renamePlaylistRow(*id, name, path.shown());
}

bool OneLibraryCueWriter::renamePlaylistById(int64_t id, const std::string &name)
{
    if (name.empty()) {
        throw std::invalid_argument("onelibrary: a playlist needs a name");
    }
    return renamePlaylistRow(id, name, "#" + std::to_string(id));
}

bool OneLibraryCueWriter::renamePlaylistRow(int64_t id, const std::string &name, const std::string &shown)
{
    SqlCipherDb &db = writeConnection();
    const auto rows = playlistRows(db);
    const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto &r) { return r.id == id; });
    if (row == rows.end()) {
        throw std::runtime_error("onelibrary: no playlist \"" + shown + "\"");
    }
    if (row->name == name) {
        return false;
    }
    for (const auto &r : rows) {
        if (r.parentId == row->parentId && r.id != id && r.name == name) {
            throw std::invalid_argument("onelibrary: \"" + name + "\" is already there");
        }
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        SqlCipherStatement update(db, "UPDATE playlist SET name = ? WHERE playlist_id = ?");
        update.bindText(1, name);
        update.bindInt64(2, id);
        update.run();
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    // Read back by the row's id, not by a path rebuilt from the old one: a
    // name that itself holds a "/" puts a slash inside the spelled path,
    // and the last '/' of it is then not the segment separator, so the
    // rebuilt path names a playlist that does not exist (#317).
    (void)runReadBack([&] {
        ReadBackStatement check(readBackConnection(),
                                "SELECT name, playlist_id_parent FROM playlist WHERE playlist_id = ?");
        check.bindInt64(1, id);
        if (!check.step() || check.columnText(0) != name || check.columnInt64(1) != row->parentId) {
            throw std::runtime_error("onelibrary: post-write verification failed, the playlist row "
                                     + std::to_string(id) + " is not renamed to \"" + name + "\"");
        }
    });
    refreshStalenessBaseline();
    return true;
}

bool OneLibraryCueWriter::movePlaylistUnder(int64_t id, int64_t newParentId, std::optional<int64_t> beforeId)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto rows = playlistRows(db);
    const auto row = std::find_if(rows.begin(), rows.end(), [&](const auto &r) { return r.id == id; });
    if (row == rows.end()) {
        throw std::invalid_argument("onelibrary: no playlist " + std::to_string(id));
    }
    if (newParentId != 0) {
        const auto parent = std::find_if(rows.begin(), rows.end(), [&](const auto &r) { return r.id == newParentId; });
        if (parent == rows.end() || !parent->isFolder) {
            throw std::invalid_argument("onelibrary: playlist " + std::to_string(newParentId) + " is no folder");
        }
        std::set<int64_t> seen;
        for (int64_t at = newParentId; at != 0 && seen.insert(at).second;) {
            if (at == id) {
                throw std::invalid_argument("onelibrary: a folder cannot go inside itself");
            }
            const auto up = std::find_if(rows.begin(), rows.end(), [&](const auto &r) { return r.id == at; });
            at = up == rows.end() ? 0 : up->parentId;
        }
    }
    for (const auto &r : rows) {
        if (r.parentId == newParentId && r.id != id && r.name == row->name) {
            throw std::invalid_argument("onelibrary: \"" + row->name + "\" is already there");
        }
    }
    const int64_t oldParentId = row->parentId;
    const std::vector<int64_t> before = levelIds(rows, newParentId);
    std::vector<int64_t> joined = before;
    std::erase(joined, id);
    auto at = joined.end();
    if (beforeId) {
        at = std::find(joined.begin(), joined.end(), *beforeId);
        if (*beforeId == id || at == joined.end()) {
            throw std::invalid_argument("onelibrary: no " + std::to_string(*beforeId) + " in that folder");
        }
    }
    joined.insert(at, id);
    if (oldParentId == newParentId && joined == before) {
        return false;
    }
    std::vector<int64_t> left = levelIds(rows, oldParentId);
    std::erase(left, id);
    db.exec("BEGIN IMMEDIATE;");
    try {
        SqlCipherStatement update(db, "UPDATE playlist SET playlist_id_parent = ? WHERE playlist_id = ?");
        update.bindInt64(1, newParentId);
        update.bindInt64(2, id);
        update.run();
        if (oldParentId != newParentId) {
            numberPlaylistLevel(db, left);
        }
        numberPlaylistLevel(db, joined);
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        const auto check = [&](int64_t parentId, const std::vector<int64_t> &want) {
            ReadBackStatement read(readBackConnection(),
                                   "SELECT playlist_id, sequenceNo FROM playlist WHERE coalesce(playlist_id_parent, 0) = ? "
                                   "ORDER BY sequenceNo, playlist_id");
            read.bindInt64(1, parentId);
            std::vector<int64_t> got;
            while (read.step()) {
                if (read.columnInt64(1) != static_cast<int64_t>(got.size())) {
                    throw std::runtime_error("onelibrary: post-write verification failed, a level is not numbered from 0");
                }
                got.push_back(read.columnInt64(0));
            }
            if (got != want) {
                throw std::runtime_error("onelibrary: post-write verification failed, the playlist row "
                                         + std::to_string(id) + " is not where it was moved");
            }
        };
        check(newParentId, joined);
        if (oldParentId != newParentId) {
            check(oldParentId, left);
        }
    });
    refreshStalenessBaseline();
    return true;
}

bool OneLibraryCueWriter::reorderPlaylistLevel(int64_t parentId, const std::vector<int64_t> &ids)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const std::vector<int64_t> now = levelIds(playlistRows(db), parentId);
    std::vector<int64_t> a = now;
    std::vector<int64_t> b = ids;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
        throw std::invalid_argument("onelibrary: a new order must hold every playlist of the level once, and nothing "
                                    "else");
    }
    if (now == ids) {
        return false;
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        numberPlaylistLevel(db, ids);
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        ReadBackStatement read(readBackConnection(),
                               "SELECT playlist_id, sequenceNo FROM playlist WHERE coalesce(playlist_id_parent, 0) = ? "
                               "ORDER BY sequenceNo, playlist_id");
        read.bindInt64(1, parentId);
        std::vector<int64_t> got;
        while (read.step()) {
            if (read.columnInt64(1) != static_cast<int64_t>(got.size())) {
                throw std::runtime_error("onelibrary: post-write verification failed, a level is not numbered from 0");
            }
            got.push_back(read.columnInt64(0));
        }
        if (got != ids) {
            throw std::runtime_error("onelibrary: post-write verification failed, the level under "
                                     + std::to_string(parentId) + " is not in its new order");
        }
    });
    refreshStalenessBaseline();
    return true;
}

size_t OneLibraryCueWriter::deletePlaylist(const std::string &path)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto id = playlistIdAtPath(db, path);
    if (!id) {
        return 0;
    }
    // Two nodes spelling one path (a "/" inside a name reads as a folder
    // separator): which one is meant is not known, so none is deleted.
    if (playlistCountAtPath(path) > 1) {
        throw std::runtime_error("onelibrary: \"" + path + "\" names more than one playlist, nothing deleted");
    }
    const auto rows = playlistRows(db);
    std::set<int64_t> doomed{*id};
    for (bool grew = true; grew;) {
        grew = false;
        for (const auto &r : rows) {
            if (doomed.count(r.parentId) && doomed.insert(r.id).second) {
                grew = true;
            }
        }
    }
    int64_t parentId = 0;
    for (const auto &r : rows) {
        if (r.id == *id) {
            parentId = r.parentId;
        }
    }
    std::vector<int64_t> level;
    for (const int64_t sibling : levelIds(rows, parentId)) {
        if (sibling != *id) {
            level.push_back(sibling);
        }
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        for (const int64_t gone : doomed) {
            SqlCipherStatement content(db, "DELETE FROM playlist_content WHERE playlist_id = ?");
            content.bindInt64(1, gone);
            content.run();
            SqlCipherStatement row(db, "DELETE FROM playlist WHERE playlist_id = ?");
            row.bindInt64(1, gone);
            row.run();
        }
        numberPlaylistLevel(db, level);
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        // By the doomed ids, not by the path: another node can spell the
        // same path when a name holds a "/" ("A / B" at the top level and
        // " B" inside the folder "A " spell alike), and would read as
        // still there though the row deleted is gone (#317).
        for (const int64_t gone : doomed) {
            ReadBackStatement left(readBackConnection(), "SELECT count(*) FROM playlist WHERE playlist_id = ?");
            left.bindInt64(1, gone);
            left.step();
            if (left.columnInt64(0) != 0) {
                throw std::runtime_error("onelibrary: post-write verification failed, \"" + path + "\" is still there");
            }
        }
    });
    refreshStalenessBaseline();
    return doomed.size();
}

bool OneLibraryCueWriter::reorderPlaylist(const std::string &playlistPath, const std::vector<std::string> &filePaths)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto id = playlistIdAtPath(db, playlistPath);
    if (!id) {
        throw std::runtime_error("onelibrary: no playlist \"" + playlistPath + "\"");
    }
    const std::vector<int64_t> now = contentOrder(db, *id);
    std::vector<int64_t> wanted;
    for (const auto &file : filePaths) {
        const std::vector<int64_t> ids = contentIdsOfFile(db, toContentPath(m_stickRoot, file));
        const auto member = std::find_if(ids.begin(), ids.end(), [&](int64_t c) {
            return std::find(now.begin(), now.end(), c) != now.end();
        });
        if (member == ids.end()) {
            throw std::invalid_argument("onelibrary: " + file + " is not in \"" + playlistPath + "\"");
        }
        wanted.push_back(*member);
    }
    return reorderPlaylistContent(playlistPath, wanted);
}

bool OneLibraryCueWriter::reorderPlaylistContent(const std::string &playlistPath, const std::vector<int64_t> &contentIds)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const auto id = playlistIdAtPath(db, playlistPath);
    if (!id) {
        throw std::runtime_error("onelibrary: no playlist \"" + playlistPath + "\"");
    }
    const std::vector<int64_t> now = contentOrder(db, *id);
    const std::vector<int64_t> &wanted = contentIds;
    if (wanted == now) {
        return false;
    }
    std::vector<int64_t> a = now;
    std::vector<int64_t> b = wanted;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    if (a != b) {
        throw std::invalid_argument("onelibrary: a new order must hold the playlist's files, each as often as now");
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        SqlCipherStatement clear(db, "DELETE FROM playlist_content WHERE playlist_id = ?");
        clear.bindInt64(1, *id);
        clear.run();
        for (size_t i = 0; i < wanted.size(); ++i) {
            SqlCipherStatement insert(db, "INSERT INTO playlist_content (playlist_id, content_id, sequenceNo) VALUES (?, ?, ?)");
            insert.bindInt64(1, *id);
            insert.bindInt64(2, wanted[i]);
            insert.bindInt64(3, static_cast<int64_t>(i + 1));
            insert.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        if (contentOrder<ReadBackStatement>(readBackConnection(), *id) != wanted) {
            throw std::runtime_error("onelibrary: post-write verification failed, \"" + playlistPath
                                     + "\" is not in the new order");
        }
    });
    refreshStalenessBaseline();
    return true;
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsForFile(const std::string &filePath)
{
    return contentIdsOfFile(verifyConnection(), toContentPath(m_stickRoot, filePath));
}

std::vector<int64_t> OneLibraryCueWriter::contentIdsForFile(const std::string &filePath, paths::AskWhoseRow &ask)
{
    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = verifyConnection();
    if (!m_rowsByPathKey) {
        RowsByPathKey byKey;
        SqlCipherStatement scan(db, "SELECT content_id, path FROM content WHERE path IS NOT NULL ORDER BY content_id");
        while (scan.step()) {
            std::string path = scan.columnText(1);
            if (const std::string key = application::normalizedPathKey(path); !key.empty()) {
                byKey[key].emplace_back(scan.columnInt64(0), std::move(path));
            }
        }
        m_rowsByPathKey = std::move(byKey);
    }
    const auto kept = m_rowsByPathKey->find(application::normalizedPathKey(contentPath));
    if (kept == m_rowsByPathKey->end()) {
        return {};
    }
    const auto onStick = [&](const std::string &path) { return rekordbox::trackFilePathOnStick(m_stickRoot, path); };
    std::vector<int64_t> ids;
    std::map<std::string, std::vector<int64_t>> otherwise;  // taken in another spelling
    for (const auto &[id, path] : kept->second) {
        if (path == contentPath) {
            ids.push_back(id);
        } else {
            otherwise[path].push_back(id);
        }
    }
    const bool exact = !ids.empty();
    std::erase_if(otherwise, [&](const auto &row) {
        const std::optional<bool> same = paths::isRowOfFile(onStick(row.first), onStick(contentPath), ask.folders);
        ask.unsure = ask.unsure || !same;
        return !same.value_or(false);
    });
    // Of those, the ones that may be another track's, which has lost its file.
    std::vector<std::string> spelled;
    for (const auto &[path, rows] : otherwise) {
        spelled.push_back(onStick(path));
    }
    const std::vector<bool> anothers = paths::mayBeAnotherTracks(spelled, onStick(contentPath), exact, ask);
    if (!exact && otherwise.size() > 1) {
        throw OneLibraryRowInTwoSpellings("onelibrary: content rows name " + contentPath + " in two spellings");
    }
    std::size_t at = 0;
    std::erase_if(otherwise, [&](const auto &) {
        const bool another = anothers[at++];
        ask.unsure = ask.unsure || another;
        return another;
    });
    if (exact) {
        return ids;
    }
    return otherwise.empty() ? ids : otherwise.begin()->second;
}

void OneLibraryCueWriter::writeAnnotationForPath(const std::string &filePath, const std::optional<int> &stars,
                                                   const std::optional<std::string> &comment)
{
    if (!stars && !comment) {
        return;
    }

    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();

    // Every row listing the file; see contentIdsOfFile().
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);

    db.exec("BEGIN IMMEDIATE;");
    try {
      for (int64_t contentId : contentIds) {
        if (stars) {
            // Stars, 0 to 5, the same scale rekordbox uses and the same
            // one domain::Track carries. Not Engine's 0-100: measured on
            // the committed fixture, whose one rated track reads 3 here
            // and three stars everywhere else.
            SqlCipherStatement set(db, "UPDATE content SET rating = ? WHERE content_id = ?");
            set.bindInt64(1, *stars);
            set.bindInt64(2, contentId);
            set.run();
        }
        if (comment) {
            // djComment, not "comment" -- the schema has no such column,
            // and a scrub that looked for one silently did nothing for a
            // while (see onelibrary_anonymizer.cpp's note).
            SqlCipherStatement set(db, "UPDATE content SET djComment = ? WHERE content_id = ?");
            set.bindText(1, *comment);
            set.bindInt64(2, contentId);
            set.run();
        }
      }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Re-read the committed result through the separate verify
    // connection before trusting it -- the same convention every other
    // write in this class follows, and it costs no extra open because
    // that connection is already held. Without it a rating that did not
    // land would still advance the staleness baseline below, so this
    // writer would record the file as its own successful change and the
    // page would tell the DJ the rating went back.
    (void)runReadBack([&] {
        SqlCipherDb &verifyDb = readBackConnection();
        for (int64_t contentId : contentIds) {
            if (stars) {
                ReadBackStatement verify(verifyDb, "SELECT rating FROM content WHERE content_id = ?");
                verify.bindInt64(1, contentId);
                verify.step();
                if (verify.columnIsNull(0) || verify.columnInt64(0) != *stars) {
                    throw std::runtime_error("onelibrary: post-write verification failed, rating did not land for "
                                             + contentPath);
                }
            }
            if (comment) {
                ReadBackStatement verify(verifyDb, "SELECT djComment FROM content WHERE content_id = ?");
                verify.bindInt64(1, contentId);
                verify.step();
                if (verify.columnText(0) != *comment) {
                    throw std::runtime_error("onelibrary: post-write verification failed, comment did not land for "
                                             + contentPath);
                }
            }
        }
    });

    refreshStalenessBaseline();
}

void OneLibraryCueWriter::writeGenreForPath(const std::string &filePath, const std::string &genre)
{
    if (!domain::isStorableText(genre)) {
        throw std::invalid_argument("onelibrary: the genre \"" + genre + "\" is not UTF-8, or ends in a blank");
    }
    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);
    if (contentIds.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row for path " + contentPath);
    }
    if (columnsOf(db, "content").count("genre_id") == 0) {
        throw std::runtime_error("onelibrary: the content table has no genre_id; not writing a genre");
    }
    if (!genre.empty()) {
        requireColumns(db, "genre", {"genre_id", "name"});
    }

    std::optional<int64_t> genreId;
    db.exec("BEGIN IMMEDIATE;");
    try {
        std::vector<MadeRow> made;
        genreId = lookupRow(db, "genre", "genre_id", "name", genre, made);
        for (int64_t contentId : contentIds) {
            SqlCipherStatement set(db, "UPDATE content SET genre_id = ? WHERE content_id = ?");
            if (genreId) {
                set.bindInt64(1, *genreId);
            } else {
                set.bindNull(1);
            }
            set.bindInt64(2, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back through the verify connection before the staleness
    // baseline moves, for the reason writeAnnotationForPath gives.
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT c.genre_id, g.name FROM content c LEFT JOIN genre g ON "
                                                          "g.genre_id = c.genre_id WHERE c.content_id = ?");
            verify.bindInt64(1, contentId);
            const bool landed = verify.step()
                && (genreId ? !verify.columnIsNull(0) && verify.columnInt64(0) == *genreId && verify.columnText(1) == genre
                            : verify.columnIsNull(0));
            if (!landed) {
                throw std::runtime_error("onelibrary: post-write verification failed, genre did not land for "
                                         + contentPath);
            }
        }
    });

    refreshStalenessBaseline();
}

OneLibraryCueWriter::RatingSinceRead OneLibraryCueWriter::writeRatingForPathIfAsRead(
    const std::string &filePath, int stars, const OneLibraryRatingsAsRead &asRead, OneLibraryRatingsAsRead *found)
{
    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();

    std::vector<int64_t> contentIds;
    db.exec("BEGIN IMMEDIATE;");
    try {
        // The rows and their ratings, read inside the transaction that
        // writes: nothing can set a rating between this look and the write.
        std::optional<RatingSinceRead> leave;
        OneLibraryRatingsAsRead now;
        try {
            OtherSpelling other;
            const AskedStick stick{m_stickRoot, m_folders};
            contentIds = contentIdsMatching(db, contentPath, &stick, &other);
            if (other.undecided()) {
                leave = RatingSinceRead::Unreadable;
            }
            for (int64_t contentId : contentIds) {
                SqlCipherStatement read(db, "SELECT typeof(rating), rating FROM content WHERE content_id = ?");
                read.bindInt64(1, contentId);
                if (!read.step()) {
                    throw std::runtime_error("onelibrary: content row " + std::to_string(contentId) + " went while read");
                }
                now.push_back(ratingAsReadFrom(contentId, read, 0));
            }
        } catch (const std::exception &) {
            leave = RatingSinceRead::Unreadable;
        }
        const auto unreadable = [](const OneLibraryRatingsAsRead &rows) {
            return std::any_of(rows.begin(), rows.end(), [](const OneLibraryRatingAsRead &r) { return !r.readable; });
        };
        if (!leave && (unreadable(now) || unreadable(asRead))) {
            leave = RatingSinceRead::Unreadable;
        }
        if (found) {
            *found = now;
        }
        const auto idsOf = [](const OneLibraryRatingsAsRead &rows) {
            std::vector<int64_t> ids;
            for (const auto &r : rows) {
                ids.push_back(r.contentId);
            }
            std::sort(ids.begin(), ids.end());
            return ids;
        };
        if (!leave && idsOf(now) != idsOf(asRead)) {
            leave = RatingSinceRead::RowsChanged;
        }
        if (!leave) {
            for (const auto &row : now) {
                const auto then = std::find_if(asRead.begin(), asRead.end(), [&](const OneLibraryRatingAsRead &r) {
                    return r.contentId == row.contentId;
                });
                if (oneLibraryStars(then->rating) != oneLibraryStars(row.rating)) {
                    leave = RatingSinceRead::Changed;
                    break;
                }
            }
        }
        if (!leave && now.empty()) {
            leave = RatingSinceRead::NotListed;
        }
        if (leave) {
            // Nothing was written. A failed read may have ended the
            // transaction already, so a refused ROLLBACK is no failure.
            try {
                db.exec("ROLLBACK;");
            } catch (...) {
            }
            return *leave;
        }
        for (int64_t contentId : contentIds) {
            SqlCipherStatement set(db, "UPDATE content SET rating = ? WHERE content_id = ?");
            set.bindInt64(1, stars);
            set.bindInt64(2, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back before it is trusted, as writeAnnotationForPath() does.
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT rating FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            if (verify.columnIsNull(0) || verify.columnInt64(0) != stars) {
                throw std::runtime_error("onelibrary: post-write verification failed, rating did not land for "
                                         + contentPath);
            }
        }
    });

    refreshStalenessBaseline();
    return RatingSinceRead::Written;
}

void OneLibraryCueWriter::writePlayCountForPath(const std::string &filePath, int playCount)
{
    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();

    // Every row listing the file; see contentIdsOfFile().
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);

    const int64_t count = std::max(0, playCount);
    db.exec("BEGIN IMMEDIATE;");
    try {
        for (int64_t contentId : contentIds) {
            SqlCipherStatement set(db, "UPDATE content SET djPlayCount = ? WHERE content_id = ?");
            set.bindInt64(1, count);
            set.bindInt64(2, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back through the verify connection before the staleness
    // baseline moves, for the reason writeAnnotationForPath gives.
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT djPlayCount FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            if (verify.columnIsNull(0) || verify.columnInt64(0) != count) {
                throw std::runtime_error("onelibrary: post-write verification failed, play count did not land for "
                                         + contentPath);
            }
        }
    });

    refreshStalenessBaseline();
}

int OneLibraryCueWriter::setTempoAndKeyForPath(const std::string &filePath, double bpm, const std::string &key,
                                               int *keysWritten)
{
    if (keysWritten) {
        *keysWritten = 0;
    }
    if (!(bpm >= 0.0) || bpm >= 1000.0) {
        throw std::invalid_argument("onelibrary: not a tempo a content row holds");
    }
    if (!domain::isStorableText(key)) {
        throw std::invalid_argument("onelibrary: the key \"" + key + "\" is not UTF-8, or ends in a blank");
    }
    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    SqlCipherDb &db = writeConnection();
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);
    if (contentIds.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row for path " + contentPath);
    }
    if (!key.empty()) {
        requireColumns(db, "key", {"key_id", "name"});
    }

    const int64_t bpmx100 = static_cast<int64_t>(bpm * 100.0 + 0.5);
    // The rows that name no key yet: only they take one.
    std::set<int64_t> keyless;
    if (!key.empty()) {
        for (int64_t contentId : contentIds) {
            SqlCipherStatement has(db, "SELECT key_id FROM content WHERE content_id = ?");
            has.bindInt64(1, contentId);
            if (has.step() && (has.columnIsNull(0) || has.columnInt64(0) == 0)) {
                keyless.insert(contentId);
            }
        }
    }
    std::optional<int64_t> keyId;
    db.exec("BEGIN IMMEDIATE;");
    try {
        std::vector<MadeRow> made;
        if (!keyless.empty()) {
            keyId = lookupRow(db, "key", "key_id", "name", key, made);
        }
        for (int64_t contentId : contentIds) {
            const bool withKey = keyId && keyless.count(contentId) > 0;
            SqlCipherStatement set(db, withKey ? "UPDATE content SET bpmx100 = ?, key_id = ? WHERE content_id = ?"
                                               : "UPDATE content SET bpmx100 = ? WHERE content_id = ?");
            int at = 1;
            set.bindInt64(at++, bpmx100);
            if (withKey) {
                set.bindInt64(at++, *keyId);
            }
            set.bindInt64(at, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back through the verify connection before the staleness
    // baseline moves, for the reason writeAnnotationForPath gives.
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT c.bpmx100, k.name FROM content c LEFT JOIN key k ON "
                                                          "k.key_id = c.key_id WHERE c.content_id = ?");
            verify.bindInt64(1, contentId);
            const bool withKey = keyId && keyless.count(contentId) > 0;
            if (!verify.step() || verify.columnIsNull(0) || verify.columnInt64(0) != bpmx100
                || (withKey && verify.columnText(1) != key)) {
                throw std::runtime_error("onelibrary: post-write verification failed, tempo or key did not land for "
                                         + contentPath);
            }
        }
    });

    refreshStalenessBaseline();
    if (keysWritten && keyId) {
        *keysWritten = static_cast<int>(keyless.size());
    }
    return static_cast<int>(contentIds.size());
}

OneLibraryCueWriter::FilledGaps OneLibraryCueWriter::fillGapsForContent(int64_t contentId, double bpm,
                                                                        const std::string &keyGiven,
                                                                        const std::string &imagePath,
                                                                        std::optional<int> playCount)
{
    checkNotStale();
    FilledGaps result;
    // A tempo or key no content row holds (a damaged export.pdb row) is
    // left out, as a cover not on the stick is: never a failed save.
    if (!(bpm >= 0.0) || bpm >= 1000.0) {
        result.leftOut.push_back("the tempo " + std::to_string(bpm) + ", which no content row holds");
        bpm = 0.0;
    }
    std::string key = keyGiven;
    if (!domain::isStorableText(key)) {
        result.leftOut.push_back("a key that is not storable text");
        key.clear();
    }
    std::string image = imagePath.empty() ? std::string() : toContentPath(m_stickRoot, imagePath);
    if (!imagePath.empty() && (image.empty() || image.find("/../") != std::string::npos)) {
        result.leftOut.push_back("the cover " + imagePath + ", which is not on this stick");
        image.clear();
    }
    SqlCipherDb &db = writeConnection();
    {
        SqlCipherStatement there(db, "SELECT 1 FROM content WHERE content_id = ?");
        there.bindInt64(1, contentId);
        if (!there.step()) {
            throw OneLibraryRowMissing("onelibrary: no content row id=" + std::to_string(contentId));
        }
    }
    // A column the content table does not have is no gap: nothing keeps it.
    const std::set<std::string> columns = columnsOf(db, "content");
    // A key or image table of another shape: no row of ours goes into it.
    const auto known = [&](const char *table, std::set<std::string> want, const std::string &field) {
        if (columnsOf(db, table) == want) {
            return true;
        }
        result.leftOut.push_back(field + ", the " + table + " table having other columns than this build knows");
        return false;
    };

    // Each column written only on a row that has none now, looked at inside
    // the transaction that writes, so nothing comes between look and write;
    // a key or image row made only when the row takes it.
    std::vector<std::string> filled;
    std::map<std::string, int64_t> value;
    db.exec("BEGIN IMMEDIATE;");
    try {
        std::vector<MadeRow> made;
        const std::vector<std::pair<std::string, std::string>> given{
            {"bpmx100", bpm > 0.0 ? "x" : ""}, {"key_id", key}, {"image_id", image}};
        for (const auto &[column, what] : given) {
            if (what.empty() || columns.count(column) == 0) {
                continue;
            }
            SqlCipherStatement has(db, "SELECT coalesce(" + column + ", 0) FROM content WHERE content_id = ?");
            has.bindInt64(1, contentId);
            if (!has.step() || has.columnInt64(0) != 0) {
                continue;
            }
            if (column == "key_id" && !known("key", {"key_id", "name"}, "the key " + key)) {
                continue;
            }
            if (column == "image_id" && !known("image", {"image_id", "path"}, "the cover " + imagePath)) {
                continue;
            }
            value[column] = column == "bpmx100" ? static_cast<int64_t>(bpm * 100.0 + 0.5)
                            : column == "key_id" ? *lookupRow(db, "key", "key_id", "name", key, made)
                                                 : *lookupRow(db, "image", "image_id", "path", image, made);
            SqlCipherStatement set(db, "UPDATE content SET " + column + " = ? WHERE content_id = ?");
            set.bindInt64(1, value[column]);
            set.bindInt64(2, contentId);
            set.run();
            filled.push_back(column);
        }
        // Raised to the plan's total, as export.pdb's setTrackPlayCount()
        // sets it, but never lowered: plays the row holds stay.
        if (playCount && columns.count("djPlayCount") > 0) {
            SqlCipherStatement has(db, "SELECT coalesce(djPlayCount, 0) FROM content WHERE content_id = ?");
            has.bindInt64(1, contentId);
            if (has.step() && has.columnInt64(0) < *playCount) {
                value["djPlayCount"] = *playCount;
                SqlCipherStatement set(db, "UPDATE content SET djPlayCount = ? WHERE content_id = ?");
                set.bindInt64(1, value["djPlayCount"]);
                set.bindInt64(2, contentId);
                set.run();
                filled.push_back("djPlayCount");
            }
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    (void)runReadBack([&] {
        for (const std::string &column : filled) {
            ReadBackStatement verify(readBackConnection(), "SELECT " + column + " FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            if (!verify.step() || verify.columnIsNull(0) || verify.columnInt64(0) != value.at(column)) {
                throw std::runtime_error("onelibrary: post-write verification failed, " + column
                                         + " did not land for content id=" + std::to_string(contentId));
            }
        }
    });
    refreshStalenessBaseline();
    result.written = filled;
    return result;
}

std::vector<OneLibraryCueWriter::ContentTempoAndKey> OneLibraryCueWriter::tempoAndKeyIdsForPath(
    const std::string &filePath)
{
    SqlCipherDb &db = writeConnection();
    std::vector<ContentTempoAndKey> rows;
    for (const int64_t contentId : contentIdsOfFile(db, toContentPath(m_stickRoot, filePath))) {
        SqlCipherStatement read(db, "SELECT c.bpmx100, c.key_id, k.name FROM content c LEFT JOIN key k ON "
                                    "k.key_id = c.key_id WHERE c.content_id = ?");
        read.bindInt64(1, contentId);
        if (!read.step()) {
            continue;
        }
        ContentTempoAndKey row;
        row.contentId = contentId;
        if (!read.columnIsNull(0)) {
            row.bpmx100 = read.columnInt64(0);
        }
        if (!read.columnIsNull(1)) {
            row.keyId = read.columnInt64(1);
        }
        if (row.keyId && *row.keyId != 0 && !read.columnIsNull(2)) {
            row.keyName = read.columnText(2);
        }
        rows.push_back(row);
    }
    return rows;
}

void OneLibraryCueWriter::checkTempoAndKeyPutBack(const TempoAndKeyPutBack &values)
{
    using Key = TempoAndKeyPutBack::Key;
    if (values.key == Key::Raw && values.rawKeyId && *values.rawKeyId != 0) {
        throw std::invalid_argument("onelibrary: a key is put back by its name, never by the id "
                                    + std::to_string(*values.rawKeyId));
    }
    if (values.key == Key::Named && (values.keyName.empty() || !domain::isStorableText(values.keyName))) {
        throw std::invalid_argument("onelibrary: the key \"" + values.keyName + "\" is empty, not UTF-8, or ends in a "
                                    "blank");
    }
    if (values.key == Key::Named) {
        // As setTempoAndKeyForPath() asks before it makes a key row.
        requireColumns(writeConnection(), "key", {"key_id", "name"});
    }
}

int OneLibraryCueWriter::putBackTempoAndKey(const std::vector<int64_t> &contentIds, const TempoAndKeyPutBack &values)
{
    using Key = TempoAndKeyPutBack::Key;
    checkTempoAndKeyPutBack(values);
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    std::vector<int64_t> written;
    std::optional<int64_t> keyId;
    db.exec("BEGIN IMMEDIATE;");
    try {
        std::vector<MadeRow> made;
        if (values.key == Key::Named) {
            // The key row of that name, made where there is none: a kept
            // id names a row of the key table as it was then.
            keyId = lookupRow(db, "key", "key_id", "name", values.keyName, made);
        } else if (values.key == Key::Raw) {
            keyId = values.rawKeyId;
        }
        for (const int64_t contentId : contentIds) {
            SqlCipherStatement has(db, "SELECT 1 FROM content WHERE content_id = ?");
            has.bindInt64(1, contentId);
            if (!has.step()) {
                continue;
            }
            const bool withKey = values.key != Key::Leave;
            SqlCipherStatement set(db, withKey ? "UPDATE content SET bpmx100 = ?, key_id = ? WHERE content_id = ?"
                                               : "UPDATE content SET bpmx100 = ? WHERE content_id = ?");
            int at = 1;
            if (values.bpmx100) {
                set.bindInt64(at++, *values.bpmx100);
            } else {
                set.bindNull(at++);
            }
            if (withKey) {
                if (keyId) {
                    set.bindInt64(at++, *keyId);
                } else {
                    set.bindNull(at++);
                }
            }
            set.bindInt64(at, contentId);
            set.run();
            written.push_back(contentId);
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        for (const int64_t contentId : written) {
            ReadBackStatement verify(readBackConnection(), "SELECT c.bpmx100, c.key_id, k.name FROM content c LEFT JOIN "
                                                          "key k ON k.key_id = c.key_id WHERE c.content_id = ?");
            verify.bindInt64(1, contentId);
            const auto same = [&](int column, const std::optional<int64_t> &wanted) {
                return wanted ? !verify.columnIsNull(column) && verify.columnInt64(column) == *wanted
                              : verify.columnIsNull(column);
            };
            bool landed = verify.step() && same(0, values.bpmx100);
            if (landed && values.key == Key::Raw) {
                landed = same(1, keyId);
            } else if (landed && values.key == Key::Named) {
                landed = !verify.columnIsNull(2) && verify.columnText(2) == values.keyName;
            }
            if (!landed) {
                throw std::runtime_error("onelibrary: post-write verification failed, the tempo and key put back did "
                                         "not land for content row " + std::to_string(contentId));
            }
        }
    });
    refreshStalenessBaseline();
    return static_cast<int>(written.size());
}

int OneLibraryCueWriter::setTrackPath(const std::string &filePath, const std::string &newFilePath)
{
    checkNotStale();

    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    const std::string newContentPath = toContentPath(m_stickRoot, newFilePath);
    // As addTrack() refuses it (#187): relink's new path comes from the
    // stick's own scan today, so this guards a caller still to come.
    refuseBesideStick(newContentPath, newFilePath);
    // content.fileName too: the reader takes a track's file name from it,
    // so a row pointed at a file under another name would show the old one.
    const std::string newFileName = pathToUtf8(pathFromUtf8(newContentPath).filename());
    SqlCipherDb &db = writeConnection();

    // Every row listing the file; see contentIdsOfFile().
    const std::vector<int64_t> contentIds = contentIdsOfFile(db, contentPath);
    if (contentIds.empty()) {
        throw OneLibraryRowMissing("onelibrary: no content row for path " + contentPath);
    }

    db.exec("BEGIN IMMEDIATE;");
    try {
        for (int64_t contentId : contentIds) {
            m_rowsByPathKey.reset();
            SqlCipherStatement set(db, "UPDATE content SET path = ?, fileName = ? WHERE content_id = ?");
            set.bindText(1, newContentPath);
            set.bindText(2, newFileName);
            set.bindInt64(3, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    // Read back through the verify connection before the staleness
    // baseline moves, for the reason writeAnnotationForPath gives.
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT path, fileName FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            if (verify.columnIsNull(0) || verify.columnText(0) != newContentPath || verify.columnIsNull(1)
                || verify.columnText(1) != newFileName) {
                throw std::runtime_error("onelibrary: post-write verification failed, the new path did not land for "
                                         + contentPath);
            }
        }
    });

    refreshStalenessBaseline();
    return static_cast<int>(contentIds.size());
}

std::vector<int64_t> OneLibraryCueWriter::rowsOfTrackNamingAnalysis(const std::string &filePath, const std::string &analyzePath)
{
    SqlCipherDb &db = writeConnection();
    if (!hasAnalysisPathColumn(db)) {
        return {};
    }
    const std::string wanted = application::normalizedPathKey(analyzePath);
    std::vector<int64_t> contentIds;
    std::vector<int64_t> ofFile;
    try {
        ofFile = contentIdsOfFile(db, toContentPath(m_stickRoot, filePath));
    } catch (const OneLibraryRowMissing &) {
        return {};  // no row lists the file (an earlier change relinked it): none names the set
    }
    for (int64_t contentId : ofFile) {
        for (const std::string &named : analysisFilesOf(db, {contentId}, true)) {
            if (application::normalizedPathKey(named) == wanted) {
                contentIds.push_back(contentId);
                break;
            }
        }
    }
    return contentIds;
}

std::vector<std::string> OneLibraryCueWriter::analysisFilesOfTrack(const std::string &filePath)
{
    SqlCipherDb &db = writeConnection();
    if (!hasAnalysisPathColumn(db)) {
        return {};
    }
    try {
        return analysisFilesOf(db, contentIdsOfFile(db, toContentPath(m_stickRoot, filePath)), true);
    } catch (const OneLibraryRowMissing &) {
        return {};
    }
}

int OneLibraryCueWriter::setAnalysisPathOfTrack(const std::string &filePath, const std::string &analyzePath,
                                                const std::string &newAnalyzePath, std::vector<int64_t> *pointedIds)
{
    checkNotStale();
    SqlCipherDb &db = writeConnection();
    const std::string contentPath = toContentPath(m_stickRoot, filePath);
    const std::vector<int64_t> contentIds = rowsOfTrackNamingAnalysis(filePath, analyzePath);
    if (contentIds.empty()) {
        return 0;
    }
    db.exec("BEGIN IMMEDIATE;");
    try {
        for (int64_t contentId : contentIds) {
            SqlCipherStatement set(db, "UPDATE content SET analysisDataFilePath = ? WHERE content_id = ?");
            set.bindText(1, newAnalyzePath);
            set.bindInt64(2, contentId);
            set.run();
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }
    (void)runReadBack([&] {
        for (int64_t contentId : contentIds) {
            ReadBackStatement verify(readBackConnection(), "SELECT analysisDataFilePath FROM content WHERE content_id = ?");
            verify.bindInt64(1, contentId);
            verify.step();
            if (verify.columnIsNull(0) || verify.columnText(0) != newAnalyzePath) {
                throw std::runtime_error("onelibrary: post-write verification failed, the new analysis path did not land for "
                                         + contentPath);
            }
        }
    });
    refreshStalenessBaseline();
    if (pointedIds != nullptr) {
        pointedIds->insert(pointedIds->end(), contentIds.begin(), contentIds.end());
    }
    return static_cast<int>(contentIds.size());
}

void OneLibraryCueWriter::propagateMissingFieldsForPath(const std::string &donorFilePath,
                                                          const std::string &targetFilePath, bool copyBpm,
                                                          bool copyKey, bool copyArtwork)
{
    if (!copyBpm && !copyKey && !copyArtwork) {
        return;
    }

    checkNotStale();

    std::string donorContentPath = toContentPath(m_stickRoot, donorFilePath);
    std::string targetContentPath = toContentPath(m_stickRoot, targetFilePath);
    SqlCipherDb &db = writeConnection();

    // Every row listing the target gets the field; see contentIdsOfFile(). From
    // the donor, the first of its rows that has one: a file listed twice
    // can carry a value on one row and nothing on the other.
    const std::vector<int64_t> donorIds = contentIdsOfFile(db, donorContentPath);
    const std::vector<int64_t> targetIds = contentIdsOfFile(db, targetContentPath);
    auto donorWith = [&](const std::string &column) {
        for (int64_t id : donorIds) {
            SqlCipherStatement has(db, "SELECT " + column + " IS NOT NULL AND " + column
                                           + " != 0 FROM content WHERE content_id = ?");
            has.bindInt64(1, id);
            if (has.step() && has.columnInt64(0) != 0) {
                return id;
            }
        }
        return donorIds.front();
    };
    const int64_t bpmDonor = copyBpm ? donorWith("bpmx100") : -1;
    const int64_t keyDonor = copyKey ? donorWith("key_id") : -1;
    const int64_t artworkDonor = copyArtwork ? donorWith("image_id") : -1;

    db.exec("BEGIN IMMEDIATE;");
    try {
        auto copyColumn = [&](const std::string &column, int64_t donorId) {
            for (int64_t targetId : targetIds) {
                SqlCipherStatement copy(db, "UPDATE content SET " + column + " = (SELECT " + column
                                                + " FROM content WHERE content_id = ?) WHERE content_id = ?");
                copy.bindInt64(1, donorId);
                copy.bindInt64(2, targetId);
                copy.run();
            }
        };
        if (copyBpm) {
            copyColumn("bpmx100", bpmDonor);
        }
        if (copyKey) {
            copyColumn("key_id", keyDonor);
        }
        if (copyArtwork) {
            copyColumn("image_id", artworkDonor);
        }
        db.exec("COMMIT;");
    } catch (...) {
        try {
            db.exec("ROLLBACK;");
        } catch (...) {
        }
        throw;
    }

    refreshStalenessBaseline();
}

std::optional<std::uint64_t> OneLibraryCueWriter::foldLogOf(const std::string &dbPath)
{
    std::error_code ec;
    if (!fs::is_regular_file(pathFromUtf8(dbPath), ec) || ec) {
        return std::nullopt;  // no database to fold into, or it cannot be looked at
    }
    try {
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
        db.exec(oneLibraryKeyPragma(dbPath));
        try {
            db.exec("PRAGMA busy_timeout = 1000;");
            SqlCipherStatement checkpoint(db, "PRAGMA wal_checkpoint(TRUNCATE);");
            checkpoint.step();
        } catch (const std::exception &) {
        }
    } catch (const std::exception &) {
        // Cannot even open it: the measurement below still says what is left.
    }
    return logBytes(pathFromUtf8(dbPath + "-wal"));
}

bool OneLibraryCueWriter::leaveLogAlone()
{
    m_leaveLogAlone = true;
    bool took = true;
    for (const std::unique_ptr<SqlCipherDb> *db : {&m_verifyDb, &m_writeDb}) {
        took = (!*db || (*db)->lib().noCheckpointOnClose((*db)->handle()) == SQLITE_OK) && took;
    }
    return took;
}

void OneLibraryCueWriter::leaveLogAloneOn(const SqlCipherDb &db) const
{
    // A connection opened after leaveLogAlone(): one that would checkpoint
    // as it closes is not opened at all (#514).
    if (m_leaveLogAlone && db.lib().noCheckpointOnClose(db.handle()) != SQLITE_OK) {
        throw std::runtime_error("onelibrary: " + m_dbPath
                                 + " was changed by another program, and this connection could not be kept from "
                                   "checkpointing into it");
    }
}

void OneLibraryCueWriter::finishWriting()
{
    // Never opened: nothing was mirrored in this save, so there is no log of
    // ours to fold and no sidecar of ours to remove.
    if (!m_writeDb) {
        return;
    }

    // One rule, deliberately: after this, either the library is one file or
    // the caller hears about it. Five review rounds went into trying to tell
    // a busy checkpoint from a broken one -- SqlCipherStatement reports every
    // non-ROW result the same way, so every attempt at classifying ended up
    // either failing good saves or warning about them. What matters is not
    // why the fold did not happen but whether it did.
    if (m_leaveLogAlone) {
        // Not one checkpoint into a database another program wrote: neither
        // the fold below nor the one SQLite makes as the last connection
        // closes, which leaveLogAlone() has switched off on every connection.
        m_verifyDb.reset();
        m_writeDb.reset();
        m_finished = true;
        return;
    }
    m_verifyDb.reset();
    // Advisory, and inside its own try: exec() throws on any non-OK rc,
    // and a throw here would reach runFinishHooks as an ERROR -- the one
    // outcome this function must never produce. 1 s, not 5: the pragma
    // makes each checkpoint attempt block on the busy handler already, so
    // three attempts at 5 s froze the GUI at "Finishing" for 15 s.
    try {
        m_writeDb->exec("PRAGMA busy_timeout = 1000;");
    } catch (const std::exception &) {
    }
    bool folded = false;
    for (int attempt = 0; attempt < 3 && !folded; ++attempt) {
        try {
            SqlCipherStatement checkpoint(*m_writeDb, "PRAGMA wal_checkpoint(TRUNCATE);");
            folded = checkpoint.step() && checkpoint.columnInt64(0) == 0;
        } catch (const std::exception &) {
            folded = false;  // busy is the common case and is what the retries are for
        }
        if (!folded && attempt + 1 < 3) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }

    // The last connection closing is itself a checkpoint: SQLite folds the
    // log and removes both sidecars. So this is where the answer is decided,
    // not in the loop above.
    m_writeDb.reset();
    m_finished = true;

    const fs::path wal = pathFromUtf8(m_dbPath + "-wal");
    const fs::path shm = pathFromUtf8(m_dbPath + "-shm");
    std::error_code ec;
    // The database itself first. fs::exists clears its error code for a
    // path that is simply not there, so on a stick that went away after
    // the last commit the -wal reads as "absent" -- which looked like the
    // clean outcome, and reported "Done" for rows that live only in a log
    // on a device that is gone.
    std::error_code dbEc;
    const bool dbThere = fs::is_regular_file(m_dbFile, dbEc) && !dbEc;
    const std::optional<std::uintmax_t> left = logBytes(wal);
    const bool known = left.has_value();
    const std::uintmax_t remaining = left.value_or(0);
    if (dbThere && known && remaining == 0) {
        // The library is one file again. A -wal that is simply gone is the
        // ordinary outcome, not a fault: the close folded it.
        fs::remove(wal, ec);
        fs::remove(shm, ec);
        return;
    }

    // Frames left, or a log we cannot measure. Always the warning type,
    // never an error: the rows are committed either way, and reporting the
    // save as unapplied would have the user save again and apply the same
    // removals twice.
    throw OneLibraryLogNotFolded(
        !dbThere ? std::string("exportLibrary.db is no longer where Device Library Plus wrote it, so the save "
                               "cannot say its rows are in the library (did the stick go away?)")
        : !known ? std::string("could not tell whether Device Library Plus still has a write-ahead log beside "
                               "exportLibrary.db, so the save cannot say its rows are in the library")
                 : "Device Library Plus kept " + std::to_string(remaining)
                       + " bytes in its write-ahead log; those rows are not in exportLibrary.db and a player "
                         "reading it would not see them");
}

}  // namespace seabass::infrastructure::onelibrary
