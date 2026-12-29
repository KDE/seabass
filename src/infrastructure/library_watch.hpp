// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/content_stamp.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure
{

// A library's own file (a database or export.pdb), or a log beside one: few,
// where songs and analysis files are many.
inline bool isLibraryFile(std::string_view file)
{
    return file.ends_with(".db") || file.ends_with(".pdb") || file.ends_with(".db-wal") || file.ends_with(".db-journal");
}

// What the libraries of a stick held when an Undo last compared them, for
// the question right before each is replaced: the copies made in between can
// take minutes, and another program may save meanwhile (#500). A library is
// its file and the two logs beside it, asked about together. A song, a cover or
// an analysis file is asked about too once it was looked at (#585): it by itself.
//
// Left open: a write between the answer and the replace or the removal, by a
// program that opens, writes and closes the file within those milliseconds. For
// a database settleForPutBack() has looked before it asks here, and looks from
// there on: what stays open there is said in it.
class LibraryWatch
{
public:
    using Since = ContentStamp::Since;

    // `stickGone`: a file that went with the stick is nobody's change.
    // `timeTells`: as DatabasePutBack::timeTells.
    explicit LibraryWatch(std::function<bool()> stickGone, std::map<std::string, std::filesystem::file_time_type> timeTells = {})
        : m_stickGone(std::move(stickGone)), m_timeTells(std::move(timeTells))
    {
    }

    // From here on the library `file` belongs to is as it is now: at the
    // start, and after each write of Seabass's own. `written`: what that write
    // put into `file`. A virus scanner that has the library at this look and
    // lets it go is told from a program that wrote it by that (#543): also at
    // the look after a log of it was written, which says nothing of what the
    // library's own file holds.
    void look(const std::string &file, const std::string *written = nullptr)
    {
        const std::string main = mainFileOf(file);
        Library now{main, {}};
        if (!isLibraryFile(main)) {
            const auto path = pathFromUtf8(main);
            now.files[0] = ContentStamp::byTimeAhead(path, stampOf(main, 0));
            now.files[0].goByTimesAhead(m_timeTells, path);
            now.held[0] = now.files[0].wasHeld() || heldWithNoSharing(main, 0, now.files[0].stamp);
            noteWritten(now, written);
            const std::string key = application::normalizedPathKey(main);
            m_others.insert(key);
            m_libraries[key] = std::move(now);
            return;
        }
        // The logs first: one written before the look at the database differs
        // from its stamp then, and is not taken for the older one (#517).
        // The database before them as well: SinceLooked::look() says why.
        const auto earlier = stampOf(main, 0);
        for (const std::size_t i : {1, 2, 0}) {
            const auto path = pathFromUtf8(main + Suffixes[i]);
            now.files[i] = i == 0 ? ContentStamp::asBefore(earlier, path, stampOf(main, i)) : ContentStamp::of(path, stampOf(main, i));
            now.files[i].goByTimesAhead(m_timeTells, pathFromUtf8(main + Suffixes[i]));
            const auto &stamp = now.files[i].stamp;
            // A log let go of right after the look is still not known whose.
            now.held[i] = now.files[i].wasHeld()
                          || (i == 0 ? heldWithNoSharing(main, i, stamp)
                                     : (stamp.present && !stamp.headRead) || knownChangedByAnother(main + Suffixes[i]));
        }
        if (now.files[0].writtenSince()) {
            now.held[1] = now.held[2] = true;
        }
        const std::string key = application::normalizedPathKey(main);
        if (main == file) {
            noteWritten(now, written);
            m_written[key] = !written ? ContentStamp::Known() : now.known ? now.known : knownAs(now.files[0].whole());
        } else if (const auto its = m_written.find(key); its != m_written.end() && now.files[0].heldInStep()) {
            now.known = its->second;
        }
        m_libraries[key] = std::move(now);
    }
    // Whether `file` is asked about here: each library, and what else was
    // looked at.
    bool watches(const std::string &file) const
    {
        return isLibraryFile(file) || m_others.contains(application::normalizedPathKey(file));
    }
    // As the constructor's, for the looks from here on.
    void goByTimesAhead(std::map<std::string, std::filesystem::file_time_type> timeTells) { m_timeTells = std::move(timeTells); }
    // Seabass is about to write it in steps: what differs is its own work
    // until the next look().
    void forget(const std::string &file) { m_libraries.erase(application::normalizedPathKey(mainFileOf(file))); }

    // Before a wait for `file`, which may end only as another program lets go
    // of it: that it had the library to itself is not seen after that (#517).
    void noteHold(const std::string &file)
    {
        const auto library = m_libraries.find(application::normalizedPathKey(mainFileOf(file)));
        if (library != m_libraries.end() && !library->second.held[0]) {
            library->second.held[0] = heldWithNoSharing(library->second.main, 0, stampOf(library->second.main, 0));
        }
    }

    // Whether `file` may be replaced or removed. One never looked at cannot
    // be told, so it may not.
    // Changed has told noteChangedByAnother(), so no rollback goes over it.
    MayReplace mayReplace(const std::string &file, std::string &why)
    {
        const auto library = m_libraries.find(application::normalizedPathKey(mainFileOf(file)));
        if (library == m_libraries.end()) {
            why = pathToUtf8(pathFromUtf8(file).filename()) + " was not looked at";
            return MayReplace::CannotTell;
        }
        // Who has a song, a cover or an analysis file open is not asked with
        // its content as for a library. Asked here, before the look: on FAT
        // and exFAT under Windows the time of what a program wrote moves only
        // as it lets go of it (#577).
        const OpenAlone alone = isLibraryFile(library->second.main) ? OpenAlone::Free : openWithoutSharing(library->second.main);
        switch (ask(library->second, why)) {
        case Since::Changed:
            noteChangedByAnother(writtenByOthers(library->second));
            noteOlderLogs(library->second);
            return MayReplace::Changed;
        case Since::CannotTell:
            return MayReplace::CannotTell;
        case Since::Held:
            return MayReplace::NotNow;
        case Since::Same:
            break;
        }
        // Its time tells that nothing was written yet: the program that has
        // it to itself may still do so.
        if (alone == OpenAlone::Refused || heldWithNoSharing(library->second.main, 0, stampOf(library->second.main, 0))) {
            return MayReplace::NotNow;
        }
        if (m_stickGone()) {
            return MayReplace::NotNow;
        }
        // Can't tell is not nobody: its time says nothing then.
        if (alone == OpenAlone::CannotTell) {
            why = pathToUtf8(pathFromUtf8(library->second.main).filename()) + " could not be looked at";
            return MayReplace::CannotTell;
        }
        return MayReplace::Yes;
    }

    // Before a rollback: each library another program changed is told to
    // noteChangedByAnother(), also one the Undo never came to.
    void noteChanged()
    {
        for (auto &[key, library] : m_libraries) {
            std::string why;
            if (ask(library, why) == Since::Changed) {
                noteChangedByAnother(writtenByOthers(library));
                noteOlderLogs(library);
            }
        }
    }

private:
    static constexpr std::array<const char *, 3> Suffixes{"", "-wal", "-journal"};
    struct Library {
        std::string main;
        std::array<ContentStamp, 3> files;
        // Another program had it with no sharing: at the look, or since for
        // the library's own file. A log also when it is known to be theirs.
        std::array<bool, 3> held{};
        // What the library's own file was written with, where it was held at
        // the look right after.
        ContentStamp::Known known;
    };

    static void noteWritten(Library &library, const std::string *written)
    {
        // Only where its time may hide a write: it is not asked for otherwise.
        if (written && library.files[0].heldInStep()) {
            library.known = knownAs(hashing::toHex(hashing::Sha256::of(*written)));
        }
    }
    static ContentStamp::Known knownAs(const std::optional<std::string> &whole)
    {
        if (!whole) {
            return {};
        }
        return [is = *whole](const std::string &its) -> std::optional<bool> { return its == is; };
    }
    // How many of Suffixes `library` has: only a library has logs.
    static std::size_t filesOf(const Library &library) { return isLibraryFile(library.main) ? Suffixes.size() : 1; }
    static std::string mainFileOf(const std::string &file)
    {
        for (const std::string_view log : {std::string_view("-wal"), std::string_view("-journal")}) {
            if (file.ends_with(log)) {
                return file.substr(0, file.size() - log.size());
            }
        }
        return file;
    }
    static StickDatabaseStamp::File stampOf(const std::string &main, std::size_t i)
    {
        const auto now = StickDatabaseStamp::fileStamp(pathFromUtf8(main + Suffixes[i]), 100);
        // A program that only reads may leave an empty log.
        return i > 0 && now.looked && now.size == 0 ? StickDatabaseStamp::File{} : now;
    }
    static bool heldWithNoSharing(const std::string &main, std::size_t i, const StickDatabaseStamp::File &is)
    {
        return is.looked && is.present && !is.headRead && fileIsHeldOpen(main + Suffixes[i]);
    }
    // The library's own file, once it or a log of it changed, and each log that
    // did: that one is theirs, also when they write the database later (#517).
    static std::vector<std::string> writtenByOthers(const Library &library)
    {
        std::vector<std::string> files{library.main};
        for (std::size_t i = 1; i < filesOf(library); ++i) {
            const auto now = stampOf(library.main, i);
            if (now.looked && library.files[i].stamp.looked && !now.sameAsFarAsRead(library.files[i].stamp)) {
                files.push_back(library.main + Suffixes[i]);
            }
        }
        return files;
    }
    // A log that stayed as it was while another program had the database to
    // itself and wrote it is of the older one. The rollback moves it (#492).
    static void noteOlderLogs(Library &library)
    {
        if (!library.held[0]) {
            return;
        }
        for (std::size_t i = 1; i < filesOf(library); ++i) {
            const auto now = stampOf(library.main, i);
            ContentStamp &before = library.files[i];
            if (!now.looked || !now.present || !before.stamp.looked || !now.sameAsFarAsRead(before.stamp)) {
                continue;
            }
            const Since one = before.contentSince(pathFromUtf8(library.main + Suffixes[i]), now);
            if (one == Since::Same || one == Since::Held) {
                noteOlderLogStayed(library.main + Suffixes[i], !library.held[i]);
            }
        }
    }
    Since ask(Library &library, std::string &why)
    {
        const Since since = compare(library, why);
        if (since == Since::Same || since == Since::Held) {
            return since;
        }
        // It may be back by the second look.
        return m_stickGone() ? Since::Same : compare(library, why);
    }
    static Since compare(Library &library, std::string &why)
    {
        Since found = Since::Same;
        why.clear();
        for (std::size_t i = 0; i < filesOf(library); ++i) {
            const auto now = stampOf(library.main, i);
            ContentStamp &before = library.files[i];
            library.held[0] = library.held[0] || (i == 0 && heldWithNoSharing(library.main, i, now));
            Since one = Since::Same;
            if (now.looked != before.stamp.looked) {
                one = Since::CannotTell;
            } else if (now.looked) {
                one = now.sameAsFarAsRead(before.stamp)
                    ? before.contentSince(pathFromUtf8(library.main + Suffixes[i]), now, i == 0 ? library.known : ContentStamp::Known())
                    : Since::Changed;
            }
            if (one == Since::Changed) {
                return one;
            }
            if (one == Since::CannotTell) {
                why = pathToUtf8(pathFromUtf8(library.main + Suffixes[i]).filename())
                      + (before.mayBeWritten() ? OpenAndMaybeWritten : " could not be looked at");
                found = one;
            } else if (one == Since::Held && found == Since::Same) {
                found = one;
            }
        }
        return found;
    }

    std::function<bool()> m_stickGone;
    std::map<std::string, std::filesystem::file_time_type> m_timeTells;
    std::map<std::string, Library> m_libraries;  // by normalizedPathKey of the main file
    // What a library's own file held at the last look at it after Seabass
    // wrote it, where that was asked for; by the same key.
    std::map<std::string, ContentStamp::Known> m_written;
    std::set<std::string> m_others;              // the keys of those that are no library
};

}  // namespace seabass::infrastructure
