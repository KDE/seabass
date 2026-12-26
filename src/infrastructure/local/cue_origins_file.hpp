// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/cue_origins.hpp"

// Where the DJ first put each cue point of a track (domain/cue_origins.hpp),
// kept on the stick under <stick>/Seabass/cue-origins
// (paths::stickCueOriginsDir), keyed by the SHA-256 of the track's ledger
// key, as the kept analyses are (kept_rekordbox_analysis_file.hpp). Keyed
// by the audio file, not a row, so it outlives a new export, a rebuilt
// Engine row, a renumbered OneLibrary row.
//
// Where the records go, one switch (CueOriginsFileLayout):
// - FilePerShard (the default): <2 hex>.tsv, the first two hex digits of
//   the key's hash, at most 256 files holding every track's record. A
//   file a track costs a whole cluster (128 kB on a big exFAT stick: 5000
//   tracks would take up to 640 MB for a few MB of records), and a save
//   writes each file it touches once.
// - FilePerTrack: <2 hex>/<30 hex>.tsv, one file a track.
//
// Format version 1, plain text, every line ending in a newline. A file is
// a header line, then one block per record:
//
//   seabass-cue-origins<TAB>1
//   record<TAB>pathKey<TAB>stickPath                     (escaped)
//   cue<TAB>library<TAB>kind<TAB>pad<TAB>loop<TAB>originMs<TAB>originEndMs
//      <TAB>colour<TAB>name<TAB>lastMs<TAB>lastEndMs<TAB>movedBy<TAB>lastBy
//      <TAB>firstUnix<TAB>lastUnix                       (one line per cue, oldest first)
//   #sha256<TAB>hex of the block's bytes above, from its record line
//
// - library: "engine", or "rekordbox:" or "onelibrary:" and the key of the
//   analysis file the row names (gui::cueOriginsLibraryOf()), escaped.
// - kind "hot" or "memory", pad 0 for a memory cue, loop "1" or "0".
// - originMs/originEndMs: where the cue was before Seabass first moved it,
//   a loop's end (0 for no loop); colour and name (escaped) as read then.
// - lastMs/lastEndMs: where Seabass last wrote it; movedBy the path that
//   first moved it, lastBy the one that last did.
// - every ms value the shortest decimal that reads back as the same double
//   (exact_double_text.hpp).
//
// Each record has its own checksum: one whose block does not parse or
// whose sum does not match is damaged alone, and so are two blocks of one
// track. A file whose header does not read, of another version, or with a
// block whose record line does not say whose it is, is damaged whole: no
// record in it is believed.
namespace seabass::infrastructure::local
{

inline constexpr int CueOriginsFormatVersion = 1;

enum class CueOriginsLayout { FilePerShard, FilePerTrack };
inline constexpr CueOriginsLayout CueOriginsFileLayout = CueOriginsLayout::FilePerShard;

struct CueOriginsLookup
{
    // Damaged: the content does not read (see above); a move may set it
    // aside. Blocked: something other than a file is where the record
    // goes (a folder). Unreadable: the file is there and could not be read
    // (an I/O error, cannot be opened, a short read): nothing is known of
    // it, so it is never set aside or written over.
    enum class Status { None, Found, Damaged, Blocked, Unreadable };
    Status status = Status::None;
    domain::CueOrigins record;
    std::string error;
    // Damaged whole: every record of the file is.
    bool wholeFile = false;
};

// The file that holds the record of `pathKey` (CueOriginsFileLayout).
std::filesystem::path cueOriginsFile(const std::filesystem::path &stickRoot, const std::string &pathKey);

// The key a Seabass before 2fc51b528 kept the record of `pathKey` under,
// in that key's own file, where it is another: a Korean name a Mac lists in
// jamo (#487). Empty where there is none. Where `pathKey` has no record,
// the record of this key is the name's record.
std::string earlierCueOriginsKey(const std::string &pathKey);

// One record's block, and a whole file of records (header, then blocks).
std::string serializeCueOrigins(const domain::CueOrigins &record);
std::string serializeCueOriginsFile(const std::vector<domain::CueOrigins> &records);

// A file's blocks, each with its own bytes as read.
struct CueOriginsBlock
{
    std::string key;  // whose record it says it is
    std::string raw;
    std::optional<domain::CueOrigins> record;  // nothing when damaged
    std::string error;
};
struct CueOriginsFileContent
{
    bool damagedWhole = false;
    // Damaged whole because a newer Seabass wrote it.
    bool newerFormat = false;
    std::string error;
    std::vector<CueOriginsBlock> blocks;
};
CueOriginsFileContent parseCueOriginsFile(const std::string &text);
// The record of `pathKey` in a parsed file.
CueOriginsLookup lookupCueOrigins(const CueOriginsFileContent &file, const std::string &pathKey);
// A file holding exactly one record (a test reading one back): Found, or
// Damaged.
CueOriginsLookup parseCueOrigins(const std::string &text);

// One record's block on its own (CueOriginsBlock::raw).
CueOriginsLookup parseCueOriginsBlock(const std::string &raw);

// The records on one stick.
class StickCueOriginsStore
{
public:
    explicit StickCueOriginsStore(std::filesystem::path stickRoot) : m_stickRoot(std::move(stickRoot)) {}

    // Called with a file's path (UTF-8) before it is created, replaced or
    // moved: a caller backs it up. If it throws, nothing is touched.
    void setBeforeChange(std::function<void(const std::string &file)> hook) { m_beforeChange = std::move(hook); }

    // A file as it is on the stick now: its status (None when absent,
    // Blocked, Unreadable, else Found with the content parsed).
    struct File
    {
        CueOriginsLookup::Status status = CueOriginsLookup::Status::None;
        std::string error;
        std::string bytes;
        CueOriginsFileContent content;
    };
    File load(const std::filesystem::path &file) const;

    CueOriginsLookup find(const std::string &pathKey) const;

    // Where a damaged record (or a file damaged whole) goes aside, beside
    // the file: "<file>.damaged-<unix>", a number after it where that is
    // taken, on the stick or in `given`. Throws when the names cannot be
    // looked at, or after 100 taken.
    std::string asideNameFor(const std::filesystem::path &file, std::int64_t nowUnix,
                             const std::set<std::string> &given = {}) const;

    // One write of one file: `records` put in place of theirs or added,
    // the blocks of `asideKeys` (the whole file, when it is damaged whole)
    // written first to `asideName`. Every other block stays byte for byte.
    // Written durably, read back and compared; a file that does not read
    // back as meant is put back as it was (or taken away when new), and
    // the aside file with it, then write() throws. Throws, writing
    // nothing, when the file is Blocked or Unreadable, or a record to
    // write has a damaged block not set aside. A file that says it already
    // is not written.
    struct Update
    {
        std::vector<domain::CueOrigins> records;
        std::set<std::string> asideKeys;
        std::string asideName;
        // Records taken away; a file left with none goes too.
        std::set<std::string> takeAway;
    };
    void write(const std::filesystem::path &file, const Update &update);
    // One write of a file's whole text (`bytes`), the way write() writes
    // what it builds: the before-change hook, durably, counted, the
    // after-write hook, read back and compared, put back as it was (or
    // taken away when new) when it does not read back. Throws, writing
    // nothing, when `bytes` do not read as a file of records, or the file
    // is Blocked, Unreadable or damaged whole (too large to read, too).
    void writeWhole(const std::filesystem::path &file, const std::string &bytes);
    // write() of one record to its file.
    void keep(const domain::CueOrigins &record);

private:
    // write() and writeWhole() from the text on: hooks, the aside file
    // (when `asideBytes` is not empty), the file, the read-back.
    void commit(const std::filesystem::path &file, const File &was, const std::string &text,
                const std::string &asideName, const std::string &asideBytes);

    std::filesystem::path m_stickRoot;
    std::function<void(const std::string &)> m_beforeChange;
};

// Test seams. After-write: called with the file after it is written and
// before it is read back; a hook that changes the file stands for a write
// that did not land as meant. Read: called before a file is read; an error
// it returns stands for an I/O error reading it. Empty, nothing is called.
// The bytes of a cue origins file (`fileBytes`, empty for a new one) with
// `record` put in place of its own block, or added: every other block
// stays byte for byte. Throws when the file is damaged whole, or the
// record's own block is.
std::string cueOriginsFileWith(const std::string &fileBytes, const domain::CueOrigins &record);

void setCueOriginsAfterWriteHookForTesting(std::function<void(const std::string &file)> hook);
void setCueOriginsReadHookForTesting(std::function<std::optional<std::string>(const std::string &file)> hook);
// Counts of what the stores wrote since the last reset (for timing).
struct CueOriginsWriteCounts
{
    int files = 0;
    int asides = 0;
};
CueOriginsWriteCounts cueOriginsWriteCounts(bool reset = false);

}  // namespace seabass::infrastructure::local
