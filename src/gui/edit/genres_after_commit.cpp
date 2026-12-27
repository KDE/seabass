// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/genres_after_commit.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <map>
#include <memory>
#include <set>

#include "application/genre_spelling.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/stick_layout.hpp"

namespace seabass::gui
{

namespace
{

void addError(std::string &errors, const std::string &what)
{
    errors += (errors.empty() ? "" : "; ") + what;
}

std::atomic<std::uint64_t> g_reads{0};

}  // namespace

std::uint64_t genreLibraryReadsForTesting()
{
    return g_reads.load();
}

std::set<std::string> writtenGenreKeys(const std::string &stickRoot, const std::vector<std::string> &written)
{
    std::set<std::string> keys;
    for (const std::string &file : written) {
        try {
            if (const std::string key = baselinePathKey(baselineStickRelativePath(stickRoot, file)); !key.empty()) {
                keys.insert(key);
            }
        } catch (const std::exception &) {
            // left out: the caller cannot name it either
        }
    }
    return keys;
}

GenreLibraries readGenreLibraries(const std::string &stickRoot, const std::string &rekordboxPath,
                                  const std::string &enginePath)
{
    ++g_reads;
    GenreLibraries out;
    out.stickRoot = stickRoot;
    const std::string pioneer =
        !rekordboxPath.empty() || enginePath.empty() ? rekordboxPath : infrastructure::catalogPathFor("rekordbox", enginePath);
    const std::string engine =
        !enginePath.empty() || rekordboxPath.empty() ? enginePath : infrastructure::catalogPathFor("engine", rekordboxPath);
    if (pioneer.empty()) {
        addError(out.error, "the stick has no export.pdb");
    } else {
        try {
            // A track entry left out (#508) has no rekordbox row here, so
            // its recorded genre is carried; every other track's is read.
            // Genres need no playlists, so damaged ones stop nothing here.
            infrastructure::rekordbox::KaitaiRekordboxReader reader(pioneer);
            reader.setTolerateDamagedEntries(true);
            out.rekordbox = reader.readTracks();
        } catch (const std::exception &e) {
            addError(out.error, std::string("export.pdb could not be read: ") + e.what());
        }
        out.oneLibraryOnStick = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(pioneer);
        if (out.oneLibraryOnStick) {
            // From a read copy, never the live file: a read-only open of a
            // WAL-mode exportLibrary.db leaves -shm and -wal beside it, on
            // rekordbox's side of a save that may have written nothing
            // there. The copy holds this save's commit, though one taken
            // before the save may still be shared: a copy is used only while
            // its stamp matches the stick, and its whole content too as long
            // as the time is too new to tell (#505), so a commit makes a new
            // one.
            // Its read hold does not wait for this save: this runs on the
            // save's worker thread, the registered writer, and
            // PrefetchRegistry::beginRead lets that thread by.
            try {
                out.oneLibrary =
                    infrastructure::onelibrary::OneLibraryReader(pioneer, infrastructure::ReadFor::Reading).readTracks();
            } catch (const std::exception &e) {
                addError(out.error, std::string("exportLibrary.db could not be read: ") + e.what());
            }
        }
    }
    if (engine.empty()) {
        addError(out.error, "the stick has no Engine library");
    } else {
        try {
            infrastructure::engine::LibdjinteropEngineReader reader(engine);
            reader.setCorrectMp3CueTiming(false);
            std::vector<domain::Track> rows = reader.readTracks();
            std::erase_if(rows, [](const domain::Track &row) { return !row.streamingSource.empty(); });
            out.engine = std::move(rows);
        } catch (const std::exception &e) {
            addError(out.error, std::string("Engine's database could not be read: ") + e.what());
        }
    }
    return out;
}

infrastructure::local::GenresAfterCommit genresFrom(const GenreLibraries &libraries,
                                                    const std::vector<std::string> &written)
{
    infrastructure::local::GenresAfterCommit out;
    out.changed = !written.empty();
    if (!libraries.whole()) {
        out.unknownKeys = writtenGenreKeys(libraries.stickRoot, written);
        return out;
    }

    // The files as the planner keys them (#474): two files that share a
    // path key each have one of their own, and a key whose rows the stick
    // cannot tell apart stays shared and unsure. So a genre is never agreed
    // across two files, and none is where it cannot be told whose it is.
    // What is handed on goes by the plain key (baselinePathKey), as before.
    const auto relativeOf = [&](const std::string &filePath) {
        return baselineStickRelativePath(libraries.stickRoot, filePath);
    };
    std::vector<std::string> library;
    for (const auto *rows : {&*libraries.rekordbox, &*libraries.engine}) {
        for (const domain::Track &row : *rows) {
            library.push_back(relativeOf(row.filePath));
        }
    }
    if (libraries.oneLibrary) {
        for (const domain::Track &row : *libraries.oneLibrary) {
            library.push_back(relativeOf(row.filePath));
        }
    }
    application::EngineUpdateStickFacts facts;
    facts.stickRoot = libraries.stickRoot;
    facts.trackKeys = std::make_shared<const application::StickTrackKeys>(libraries.stickRoot, library,
                                                                           std::vector<std::string>{});
    const application::StickTrackKeys &keys = *facts.trackKeys;
    const auto keyOf = [&](const std::string &filePath, std::string *relative = nullptr) {
        const std::string rel = relativeOf(filePath);
        if (relative != nullptr) {
            *relative = rel;
        }
        return rel.empty() ? std::string() : keys.keyOf(rel);
    };
    std::set<std::string> writtenFiles;  // by the files' keys
    for (const std::string &file : written) {
        try {
            if (const std::string key = keyOf(file); !key.empty()) {
                writtenFiles.insert(key);
            }
        } catch (const std::exception &) {
            // left out, as writtenGenreKeys leaves it out
        }
    }

    struct File
    {
        std::string plainKey;  // baselinePathKey of its paths
        std::set<std::string> spellings;  // every library's stick-relative paths of it
        std::set<std::string> rekordboxSpellings;  // export.pdb's stick-relative paths
        std::vector<const std::string *> rekordbox;  // genres, export.pdb's rows
        std::vector<const std::string *> oneLibrary;  // OneLibrary's rows
        std::vector<const std::string *> engine;      // Engine's rows
        std::size_t engineRows = 0;
        bool unread = false;  // a row's genre could not be read (Track::genreUnread)
    };
    std::map<std::string, File> files;  // by the file's key
    const auto fileAt = [&](const std::string &key, const std::string &relative) -> File & {
        File &file = files[key];
        if (file.plainKey.empty()) {
            file.plainKey = baselinePathKey(relative);
        }
        file.spellings.insert(relative);
        return file;
    };
    std::map<const domain::Track *, std::string> rekordboxKey;
    for (const domain::Track &row : *libraries.rekordbox) {
        std::string relative;
        if (const std::string key = keyOf(row.filePath, &relative); !key.empty()) {
            rekordboxKey.emplace(&row, key);
            File &file = fileAt(key, relative);
            file.rekordboxSpellings.insert(relative);
            file.rekordbox.push_back(&row.genre);
            file.unread = file.unread || row.genreUnread;
        }
    }
    if (libraries.oneLibrary) {
        for (const domain::Track &row : *libraries.oneLibrary) {
            std::string relative;
            if (const std::string key = keyOf(row.filePath, &relative); !key.empty()) {
                File &file = fileAt(key, relative);
                file.oneLibrary.push_back(&row.genre);
                file.unread = file.unread || row.genreUnread;
            }
        }
    }
    // Engine's rows go to the file the planner pairs them with, whatever
    // Engine calls the path: by the path of the paired row, so a row it
    // does not pair goes with a paired row of the same path (a second row
    // of one file), else under its own.
    std::map<std::string, std::string> keyByEnginePath;
    std::set<std::string> undecided;  // keys an Engine path ties to two files
    for (const auto &[ours, theirs] :
         application::engineUpdatePairs(*libraries.rekordbox, *libraries.engine, facts)) {
        const auto known = rekordboxKey.find(ours);
        if (known == rekordboxKey.end()) {
            continue;
        }
        const std::string &key = known->second;
        const auto [at, first] = keyByEnginePath.emplace(keyOf(theirs->filePath), key);
        if (!first && at->second != key) {
            undecided.insert(at->second);
            undecided.insert(key);
        }
    }
    for (const domain::Track &row : *libraries.engine) {
        std::string relative;
        std::string key = keyOf(row.filePath, &relative);
        if (const auto paired = keyByEnginePath.find(key); paired != keyByEnginePath.end()) {
            key = paired->second;
        }
        if (!key.empty()) {
            File &file = fileAt(key, relative);
            file.engine.push_back(&row.genre);
            ++file.engineRows;
            file.unread = file.unread || row.genreUnread;
        }
    }

    // Plain keys of files the stick tells apart (#474): handed on by exact
    // path, so one twin unknown or agreed says nothing of the other.
    std::map<std::string, int> filesUnder;
    for (const auto &[key, file] : files) {
        ++filesUnder[file.plainKey];
    }
    for (const auto &[plain, count] : filesUnder) {
        if (count > 1 && keys.unsure().count(plain) == 0) {
            out.apartKeys.insert(plain);
        }
    }
    // A recorded genre is carried only where the planner, which compares
    // export.pdb with Engine, had something to show: where those two differ
    // (that difference is the question). Not where they agree and OneLibrary
    // does not (rekordbox exported the Device Library only), nor where they
    // could not be compared: carried there, the old genre would later read
    // as "rekordbox changed it" over a genre set on the player again. Such
    // files are forgotten, written or not.
    for (const auto &[key, file] : files) {
        const bool apart = out.apartKeys.count(file.plainKey) != 0;
        if (apart) {
            out.apartPaths.insert(file.spellings.begin(), file.spellings.end());
        }
        const auto unknown = [&] {
            if (apart) {
                out.unknownPaths.insert(file.spellings.begin(), file.spellings.end());
            } else {
                out.unknownKeys.insert(file.plainKey);
            }
        };
        const bool inBoth = !file.rekordbox.empty() && file.engineRows != 0;
        if (file.rekordboxSpellings.size() != 1 || file.engineRows == 0 || file.unread || undecided.count(key) != 0
            || keys.unsure().count(key) != 0) {
            // In both and still not compared: unread, two spellings, an
            // Engine path tied to two files, or rows the stick cannot tell
            // apart from another file's (#474).
            if (writtenFiles.count(key) != 0 || inBoth) {
                unknown();
            }
            continue;
        }
        const std::string folded = application::foldedGenre(*file.rekordbox.front());
        const auto same = [&](const std::string *genre) { return application::foldedGenre(*genre) == folded; };
        const bool rekordboxAndEngine = std::all_of(file.rekordbox.begin(), file.rekordbox.end(), same)
            && std::all_of(file.engine.begin(), file.engine.end(), same);
        if (!rekordboxAndEngine) {
            continue;  // export.pdb and Engine differ: the recorded genre is carried
        }
        if (std::all_of(file.oneLibrary.begin(), file.oneLibrary.end(), same)) {
            out.agreed.emplace(infrastructure::local::GenreTrack{file.plainKey, *file.rekordboxSpellings.begin()},
                               *file.rekordbox.front());
        } else {
            unknown();
        }
    }
    for (const std::string &key : writtenFiles) {
        if (files.count(key) == 0) {
            out.unknownKeys.insert(baselinePathKey(key));  // in no library at all
        }
    }
    return out;
}

}  // namespace seabass::gui
