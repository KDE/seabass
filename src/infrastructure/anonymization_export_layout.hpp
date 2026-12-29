// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <regex>
#include <string>
#include <string_view>

// What an anonymized export is allowed to contain, in one place, because
// two pieces of code have to agree about it: the anonymizer decides what
// to copy out of a real stick, and the verifier refuses the export if it
// finds anything else. When those two lists were written separately, a
// real stick carrying a file neither of them knew about (playlists3.sync,
// playlists3Plus.sync, RBFLTR.DAT) produced an export that the verifier
// then refused -- correct, but it made the feature unusable rather than
// dropping the file.
//
// The rule is an allowlist rather than a list of things to remove. A
// rekordbox version that adds a new side file must not be able to leak
// it, and must not be able to block an export either: anything not named
// here is dropped by the anonymizer before the verifier ever sees it.

#include "infrastructure/anonymization_placeholder.hpp"

namespace seabass::infrastructure
{

// Files kept inside <export>/rekordbox/rekordbox/. Everything else in
// that directory is removed.
//
// export.pdb        the catalog, scrubbed in place
// exportLibrary.db  the Device Library Plus mirror, scrubbed in place
// exportExt.pdb     the My Tag vocabulary, scrubbed in place (issue #1)
//
// exportExt.pdb was deliberately absent until it had an anonymizer: My
// Tag names are free text a DJ typed, so the file was deleted and no
// donated set ever carried one. Nothing Seabass does with My Tags could
// then be exercised against real-shaped data. It is kept now only
// because every name in it is overwritten -- and the anonymizer removes
// it again if that overwrite does not commit, so a file that is present
// here is one that was scrubbed.
//
// Deliberately absent, and each for a reason:
// *.sync            rekordbox's playlist sync state -- carries playlist
//                   names, no anonymizer
// RBFLTR.DAT        the saved browse filters -- carries My Tag and
//                   genre selections, no anonymizer
// *-shm, *-wal      SQLite side files, unscrubbed by definition
inline bool isKeptRekordboxCatalogFile(std::string_view name)
{
    return name == "export.pdb" || name == "exportLibrary.db" || name == "exportExt.pdb";
}

// Files kept inside <export>/engine/Database2/. Everything else in that
// directory is removed.
//
// m.db  the Engine catalog, scrubbed in place
//
// Deliberately absent, and this one was found shipping real data:
//
// hm.db     the play HISTORY -- its own Track table with real titles,
//           artists, albums and full directory paths, plus which set
//           each track was played in. Nothing anonymized it, because
//           the anonymizer only ever opened m.db, and the whole
//           Database2 directory was copied wholesale. It is not needed
//           for cue sync, cleanup or health, so it goes rather than
//           gaining a second anonymizer to keep correct.
// sm.db,    streaming-service catalogs. Empty in every library sampled,
// stm.db    carry no cue or file data, and would need scrubbing too.
// *-journal SQLite rollback journals: transient by nature, hold
//           PRE-write pages, and are exactly where the content the
//           anonymizer just replaced would survive.
inline bool isKeptEngineDatabaseFile(std::string_view name)
{
    return name == "m.db";
}

// Whether a file or folder at `path` in USBANLZ has a name rekordbox gives:
// P05D/000117F3/ANLZ0000.DAT. Any other can have the name of a person or a
// computer in it, so it stays out of an export (#613).
inline bool isAnalysisTreeEntry(const std::string &path, bool folder)
{
    static const std::regex folders("P[0-9A-F]{3}(/[0-9A-F]{8})?");
    static const std::regex files("P[0-9A-F]{3}/[0-9A-F]{8}/ANLZ[0-9A-F]{4}\\.(DAT|EXT|2EX)");
    return std::regex_match(path, folder ? folders : files);
}

// Whether MANIFEST.txt may name a file or folder that was left out: one that
// rekordbox, Engine or SQLite named. Any other, a copy made by hand or by a
// program that syncs folders, can have the name of a person or a computer in
// it, and is only counted.
inline bool mayNameDroppedFile(const std::string &name)
{
    static const std::regex form(
        "(hm|sm|stm)\\.db(-journal|-wal|-shm)?|m\\.db-(journal|wal|shm)|(export|exportExt)\\.pdb|RBFLTR\\.DAT"
        "|exportLibrary\\.db(-journal|-wal|-shm)?|playlists[0-9](Plus)?\\.sync"
        "|USBANLZ[/\\\\]P[0-9A-F]{3}[/\\\\][0-9A-F]{8}[/\\\\]ANLZ[0-9A-F]{4}\\.(DAT|EXT|2EX)( \\(.*)?");
    return std::regex_match(name, form);
}

// A path inside an export, as a report may say it: reports are pasted into
// tickets, and a file somebody named can have a song's name. What rekordbox,
// Engine, SQLite and Seabass name stays; of anything else, only the ending of
// a file, and only one that is known: in "Mr.Somebody" it is a name (#613).
// `folder`: the last part is a folder, which has no ending.
inline std::string pathInReport(const std::string &path, bool folder = false)
{
    static const std::regex known(
        "\\.|\\.\\.|rekordbox|engine|USBANLZ|P[0-9A-F]{3}|[0-9A-F]{8}|ANLZ[0-9A-F]{4}\\.(DAT|EXT|2EX)"
        "|(MYSETTING2?|DEVSETTING|DJMMYSETTING)\\.DAT|Database2|m\\.db|OverviewData|[0-9]+\\.rgb"
        "|[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}|MANIFEST\\.txt|files\\.tsv"
        "|SET-EXPECTATIONS\\.txt|REFUSAL-BASELINE\\.txt");
    static const std::regex ending("\\.(DAT|EXT|2EX|pdb|db|sync|rgb|jpg|jpeg|png|txt|tsv|csv|xml|zip)", std::regex::icase);
    std::string shown;
    for (std::size_t from = 0; from <= path.size();) {
        const std::size_t slash = path.find_first_of("/\\", from);
        const bool last = slash == std::string::npos;
        const std::string part = path.substr(from, last ? std::string::npos : slash - from);
        const std::size_t dot = part.rfind('.');
        const std::string end = dot == std::string::npos ? std::string() : part.substr(dot);
        if (part.empty() || std::regex_match(part, known) || mayNameDroppedFile(part)) {
            shown += part;
        } else if (last && !folder && (std::regex_match(end, ending) || isExportedAudioEnding(end))) {
            shown += "(name left out)" + end;
        } else {
            shown += "(name left out)";
        }
        if (last) {
            break;
        }
        shown += '/';
        from = slash + 1;
    }
    return shown;
}

}  // namespace seabass::infrastructure
