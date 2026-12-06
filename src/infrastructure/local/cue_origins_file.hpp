// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

#include "domain/cue_origins.hpp"

// Where the DJ first put each cue point of a track (domain/cue_origins.hpp),
// kept on the stick: <stick>/Seabass/cue-origins/<2 hex>/<30 hex>.tsv
// (paths::stickCueOriginsDir), one file per audio file: the first 32 hex
// digits of the SHA-256 of the track's ledger key, as for the kept analyses
// (kept_rekordbox_analysis_file.hpp), the first two naming a folder, so no
// folder holds more than a few hundred records on a stick of 100 000
// tracks (FAT32 looks a name up by reading its folder). Keyed by the file,
// not a row, so it outlives a new export, a rebuilt Engine row, a
// renumbered OneLibrary row.
//
// Format version 1, plain text, every line ending in a newline:
//
//   seabass-cue-origins<TAB>1
//   pathKey<TAB>key                                      (escaped)
//   stickPath<TAB>/Contents/...                          (escaped)
//   cue<TAB>library<TAB>kind<TAB>pad<TAB>loop<TAB>originMs<TAB>originEndMs
//      <TAB>colour<TAB>name<TAB>lastMs<TAB>lastEndMs<TAB>movedBy<TAB>firstUnix<TAB>lastUnix
//                                                        (one line per cue, oldest first)
//   #sha256<TAB>hex of every byte above
//
// - library: "engine", or "rekordbox:" or "onelibrary:" and the key of the
//   analysis file the row names (gui::cueOriginsLibraryOf()), escaped.
// - kind "hot" or "memory", pad 0 for a memory cue, loop "1" or "0".
// - originMs/originEndMs: where the cue was before Seabass first moved it,
//   a loop's end (0 for no loop); colour and name (escaped) as read then.
// - lastMs/lastEndMs: where Seabass last wrote it.
// - every ms value the shortest decimal that reads back as the same double
//   (exact_double_text.hpp).
//
// A reader that meets another version, a line out of order, a bad field or
// a checksum that does not match refuses the file: Damaged, nothing in it
// believed, and a move over it is refused rather than writing a new one.
namespace seabass::infrastructure::local
{

inline constexpr int CueOriginsFormatVersion = 1;

struct CueOriginsLookup
{
    // Blocked: something other than a file is where the record goes (a
    // folder): it is neither read nor written over.
    enum class Status { None, Found, Damaged, Blocked };
    Status status = Status::None;
    domain::CueOrigins record;
    std::string error;
};

std::filesystem::path cueOriginsFile(const std::filesystem::path &stickRoot, const std::string &pathKey);

std::string serializeCueOrigins(const domain::CueOrigins &record);
CueOriginsLookup parseCueOrigins(const std::string &text);

// The records on one stick. Before a file is created or replaced,
// `beforeChange` is called with its path (UTF-8): a save backs it up and
// protects it for the change. If it throws, the file is not touched. A
// record is read back after it is written and compared with what was meant;
// a write that does not read back throws. Every write is durable.
class StickCueOriginsStore
{
public:
    explicit StickCueOriginsStore(std::filesystem::path stickRoot) : m_stickRoot(std::move(stickRoot)) {}

    void setBeforeChange(std::function<void(const std::string &file)> hook) { m_beforeChange = std::move(hook); }

    CueOriginsLookup find(const std::string &pathKey) const;
    // Written, read back and compared. A file that does not read back as
    // meant is put back as it was before (or taken away again when there
    // was none), then keep() throws: a bad write never stays on the stick
    // to make the track's record unreadable later.
    void keep(const domain::CueOrigins &record);
    // A damaged record moved aside, beside where it was, as
    // "<name>.tsv.damaged-<unix>" (a number after it where that is taken):
    // its bytes stay on the stick for a person, and the next keep() starts
    // a new one. The hook is told both files first. Returns the new name.
    std::string moveAside(const std::string &pathKey, std::int64_t nowUnix);

private:
    std::filesystem::path m_stickRoot;
    std::function<void(const std::string &)> m_beforeChange;
};

// Test seam: called with the record's file after it is written and before
// it is read back; empty, nothing is called. A hook that changes the file
// stands for a write that did not land as meant.
void setCueOriginsAfterWriteHookForTesting(std::function<void(const std::string &file)> hook);

}  // namespace seabass::infrastructure::local
