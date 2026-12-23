// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/settle_for_put_back.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/undo_fingerprint.hpp"

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

namespace
{

struct SettleHooks
{
    std::function<void(const std::string &)> during;
    std::function<void(const std::string &)> after;
    bool fails = false;
};

SettleHooks &settleHooks()
{
    static SettleHooks hooks;
    return hooks;
}

fs::path beside(const fs::path &path, const char *suffix)
{
    fs::path out = path;
    out += suffix;
    return out;
}

std::vector<fs::path> sidecarsWithContent(const fs::path &database)
{
    std::vector<fs::path> full;
    for (const char *sidecar : {"-wal", "-journal"}) {
        const fs::path side = beside(database, sidecar);
        if (sidecarHasContent(side)) {
            full.push_back(side);
        }
    }
    return full;
}

}  // namespace

void setSettleForPutBackHooksForTesting(std::function<void(const std::string &db)> during,
                                        std::function<void(const std::string &db)> after, bool fails)
{
    settleHooks() = {std::move(during), std::move(after), fails};
}

PutBackPrepared settleForPutBack(const DatabasePutBack &putBack, std::string &failure)
{
    const fs::path &target = putBack.target;
    // What an earlier put-back a pull stopped left set aside goes now.
    for (const char *sidecar : {"-wal", "-journal"}) {
        const fs::path aside = beside(beside(target, sidecar), SetAsideSuffix);
        std::error_code asideEc;
        if (existsAsWindowsSaysIt(longPathSafe(aside), asideEc)) {
            std::string why;
            if (!removeEntry(aside, why)) {
                std::cerr << "put back: could not remove " << pathToUtf8(aside) << ", set aside before: " << why << '\n';
            }
        }
    }
    if (sidecarsWithContent(target).empty()) {
        return PutBackPrepared::Ready;
    }
    std::error_code statusEc;
    const fs::file_status status = fs::status(longPathSafe(target), statusEc);
    // One that cannot be looked at has nothing to settle a log into either:
    // it is replaced with the log out of the way.
    const bool missing = status.type() == fs::file_type::not_found || !fs::status_known(status);
    if (!missing && status.type() != fs::file_type::regular) {
        // A folder in its place, say: the replace fails and says so.
        return PutBackPrepared::Ready;
    }
    // Not on a stick going away: SQLite would write into what is left of it.
    const auto pulled = [&] {
        if (!putBack.stickGone()) {
            return false;
        }
        failure = "could not put " + pathToUtf8(target) + " back: the stick was taken out";
        return true;
    };
    if (pulled()) {
        return PutBackPrepared::Failed;
    }
    // What it holds now is one more state of Seabass's own, unless the undo
    // goes on over a yes (SaveContext decides): an undo pulled from here on
    // finds it so (#413). A rollback notes nothing, so the file is not read
    // for one.
    const auto settled = [&] {
        if (observingDurableWrites() && !puttingBackOnThisThread()) {
            if (const auto whole = undoWholeHashOfFile(target)) {
                noteSettledInPlace(pathToUtf8(target), *whole);
            }
        }
        if (settleHooks().after) {
            settleHooks().after(pathToUtf8(target));
        }
        return PutBackPrepared::Ready;
    };
    std::string why = fs::status_known(status) ? "the database is not there" : "it could not be looked at";
    if (!missing) {
        if (settleHooks().during) {
            settleHooks().during(pathToUtf8(target));
        }
        if (pulled()) {
            return PutBackPrepared::Failed;
        }
        why = "refused for a test";
        if (!settleHooks().fails && settleSidecarsInPlace(target, why)) {
            // SQLite does not flush the folder after removing its log. A
            // pull must not find that log again beside the older database.
            fsyncDirectoryContaining(pathToUtf8(target));
            return settled();
        }
    }
    if (pulled()) {
        return PutBackPrepared::Failed;
    }
    // Another program may be why SQLite refused, so what is there is looked
    // at before each step from here on: what that program writes is not put
    // anything over.
    std::vector<std::pair<fs::path, fs::path>> setAside;
    const auto look = [&] {
        std::vector<StickDatabaseStamp::File> now{StickDatabaseStamp::fileStamp(target, 100)};
        for (const char *sidecar : {"-wal", "-journal"}) {
            const fs::path side = beside(target, sidecar);
            const auto moved =
                std::find_if(setAside.begin(), setAside.end(), [&](const auto &names) { return names.first == side; });
            // Where it is now, unless there is a new one in its place.
            now.push_back(StickDatabaseStamp::fileStamp(
                moved != setAside.end() && !sidecarHasContent(side) ? moved->second : side, 100));
            if (now.back().looked && now.back().size == 0) {
                now.back() = {};  // a program that only reads may leave an empty one
            }
        }
        return now;
    };
    auto before = look();
    // A file that could not be looked at before either says nothing. One
    // that can no longer be, or now can, is not known to be changed: nothing
    // is put over it, and no program is blamed.
    enum class Since { Same, Changed, CannotTell };
    Since since = Since::Same;
    fs::path notLookedAt;
    const auto compare = [&] {
        const auto now = look();
        Since found = Since::Same;
        for (std::size_t i = 0; i < now.size(); ++i) {
            if (now[i].looked != before[i].looked) {
                found = Since::CannotTell;
                notLookedAt = i == 0 ? target : beside(target, i == 1 ? "-wal" : "-journal");
            } else if (now[i].looked && !now[i].sameAsFarAsRead(before[i])) {
                return Since::Changed;
            }
        }
        return found;
    };
    const auto changedMeanwhile = [&] {
        since = compare();
        // A stick that went is nobody's change, and it may be back by the
        // second look.
        if (since != Since::Same) {
            since = putBack.stickGone() ? Since::Same : compare();
        }
        return since != Since::Same;
    };
    const fs::path restored = beside(target, RestoredBesideSuffix);
    // The database keeps its own log: what is on the stick stays whole. Not
    // where another program is seen to have written the database without it:
    // the log is of an older one then, and goes at the next put-back.
    const auto undoSetAside = [&] {
        std::error_code ec;
        const auto now = StickDatabaseStamp::fileStamp(target, 100);
        const bool stillItsLog = !now.looked || !before.front().looked || now.sameAsFarAsRead(before.front());
        for (const auto &[side, aside] : setAside) {
            if (stillItsLog && !sidecarHasContent(side)) {
                fs::rename(longPathSafe(aside), longPathSafe(side), ec);
            }
        }
        fs::remove(longPathSafe(restored), ec);
        fsyncDirectoryContaining(pathToUtf8(target));
    };
    const auto leftAsItIs = [&] {
        failure = "could not put " + pathToUtf8(target) + " back";
        if (since == Since::Changed) {
            noteChangedByAnother({pathToUtf8(target)});
            failure += lastReplaceNote();
        } else {
            failure += ": " + pathToUtf8(notLookedAt.filename()) + " could not be looked at";
        }
        undoSetAside();
        return PutBackPrepared::Failed;
    };
    // Settled in a copy on this computer, which no other program holds. Put
    // over the database it says what the log beside it says once more, and
    // after that it does not need the log: whole at every step (#418). Where
    // a reader let only part of the log into the database, the names below
    // changing one after the other are not.
    if (!missing && !settleHooks().fails) {
        std::string copyWhy;
        try {
            const DatabaseReadCopy copy(target, target.filename());
            if (pulled()) {
                return PutBackPrepared::Failed;
            }
            if (settleSidecarsInPlace(copy.path(), copyWhy)
                && !copyFileDurablyAtomic(pathToUtf8(copy.path()), pathToUtf8(restored))) {
                copyWhy = "could not write " + pathToUtf8(restored.filename()) + lastReplaceNote();
            }
        } catch (const std::exception &e) {
            copyWhy = e.what();
        }
        if (copyWhy.empty()) {
            std::error_code ec;
            bool ended = retryWhileOpen(pathToUtf8(target), [&] {
                if (changedMeanwhile()) {
                    return true;
                }
                const auto its = StickDatabaseStamp::fileStamp(restored, 100);
                fs::rename(longPathSafe(restored), longPathSafe(target), ec);
                if (!ec) {
                    before.front() = its;
                }
                return !ec;
            });
            if (since != Since::Same) {
                return leftAsItIs();
            }
            if (ended) {
                fsyncDirectoryContaining(pathToUtf8(target));
                for (const fs::path &side : sidecarsWithContent(target)) {
                    ended = ended && retryWhileOpen(pathToUtf8(side), [&] {
                        return changedMeanwhile() || removeEntry(side, copyWhy);
                    });
                    if (since != Since::Same) {
                        return leftAsItIs();
                    }
                }
                fsyncDirectoryContaining(pathToUtf8(target));
            }
            if (ended) {
                return settled();
            }
            copyWhy = ec ? ec.message() : copyWhy;
        }
        why += "; nor through a copy: " + copyWhy;
    }
    // Said in the log, not to the person: it is put back without that.
    std::cerr << "put back: could not settle the sidecars of " << pathToUtf8(target) << " (" << why
              << "); putting it back with them set aside\n";
    if (pulled()) {
        return PutBackPrepared::Failed;
    }
    // The last resort. The content in full beside it first, so the names
    // change quickly: the sidecars aside, then the database.
    if (!putBack.writeTo(pathToUtf8(restored))) {
        failure = "could not write " + pathToUtf8(restored) + lastReplaceNote();
        std::error_code ec;
        fs::remove(longPathSafe(restored), ec);
        return PutBackPrepared::Failed;
    }
    if (changedMeanwhile()) {
        return leftAsItIs();
    }
    // Looked at again: SQLite's attempt may have removed one already.
    for (const fs::path &side : sidecarsWithContent(target)) {
        const fs::path aside = beside(side, SetAsideSuffix);
        std::error_code ec;
        const bool ended = retryWhileOpen(pathToUtf8(side), [&] {
            if (changedMeanwhile()) {
                return true;
            }
            fs::rename(longPathSafe(side), longPathSafe(aside), ec);
            return !ec;
        });
        if (since != Since::Same) {
            return leftAsItIs();
        }
        if (!ended) {
            failure = "could not set " + pathToUtf8(side.filename()) + " aside to put " + pathToUtf8(target)
                      + " back: " + ec.message();
            undoSetAside();
            return PutBackPrepared::Failed;
        }
        setAside.emplace_back(side, aside);
        // One that could not be looked at may look otherwise by its new name.
        if (auto &its = before[side == beside(target, "-wal") ? 1 : 2]; !its.looked) {
            its = look()[side == beside(target, "-wal") ? 1 : 2];
        }
    }
    // On the stick before the database is: a pull must not find the log
    // still under its own name beside the database put back.
    fsyncDirectoryContaining(pathToUtf8(target));
    std::error_code ec;
    const bool ended = retryWhileOpen(pathToUtf8(target), [&] {
        if (changedMeanwhile()) {
            return true;
        }
        fs::rename(longPathSafe(restored), longPathSafe(target), ec);
        return !ec;
    });
    if (since != Since::Same) {
        return leftAsItIs();
    }
    if (!ended) {
        failure = "could not put " + pathToUtf8(target) + " back" + lastReplaceNote() + ": " + ec.message();
        undoSetAside();
        return PutBackPrepared::Failed;
    }
    fsyncDirectoryContaining(pathToUtf8(target));
    if (isEngineDbPath(pathToUtf8(target))) {
        noteAnalysisFileWritten(pathToUtf8(target));
    }
    if (putBack.contentHash) {
        noteSettledInPlace(pathToUtf8(target), putBack.contentHash());
    }
    for (const auto &[side, aside] : setAside) {
        std::string removeWhy;
        if (!removeEntry(aside, removeWhy)) {
            std::cerr << "put back: could not remove " << pathToUtf8(aside) << ": " << removeWhy << '\n';
        }
    }
    return PutBackPrepared::Written;
}

}  // namespace seabass::infrastructure
