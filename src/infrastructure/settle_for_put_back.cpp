// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/settle_for_put_back.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "infrastructure/content_stamp.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/question_pace.hpp"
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
    std::function<void(const std::string &)> beforeOpen;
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

// Whether another program changed a database, or a log beside it, since this
// was made. A file that could not be looked at then either says nothing. One
// that can no longer be, or now can, is not known to be changed: nothing is
// put over it, and no program is blamed.
class SinceLooked
{
public:
    using Since = ContentStamp::Since;

    explicit SinceLooked(const DatabasePutBack &putBack)
        : m_database(putBack.target), m_stickGone(putBack.stickGone), m_known(putBack.known), m_before(look())
    {
        for (std::size_t i = 0; i < m_before.size(); ++i) {
            m_before[i].goByTimesAhead(putBack.timeTells, beside(m_database, suffixOf(i)));
        }
        for (std::size_t i = 0; i < m_before.size(); ++i) {
            const auto &stamp = m_before[i].stamp;
            m_heldFirst.push_back(m_before[i].wasHeld()
                                  || (stamp.present && !stamp.headRead
                                      // Let go of right after the look, a log is still not known whose.
                                      && (i > 0 || fileIsHeldOpen(pathToUtf8(whereIs(i)))))
                                  || (i > 0 && m_before.front().writtenSince())
                                  || (i > 0 && knownChangedByAnother(pathToUtf8(beside(m_database, suffixOf(i))))));
        }
        // It may be let go of before the first question.
        m_databaseWasHeld = m_heldFirst.front();
    }

    Since ask()
    {
        since = compare();
        m_wentMeanwhile = false;
        // A stick that went is nobody's change, and it may be back by the
        // second look.
        if (since != Since::Same) {
            m_wentMeanwhile = m_stickGone();
            since = m_wentMeanwhile ? Since::Same : compare();
        }
        return since;
    }
    // ask() in a wait, who has each file open asked at `pace` (#541): an
    // answer that another program has one may be of up to
    // QuestionPace::Every ago; one that nobody has it is of this question.
    Since askAtPace(QuestionPace &pace)
    {
        m_pace = &pace;
        try {
            ask();
        } catch (...) {
            m_pace = nullptr;
            throw;
        }
        m_pace = nullptr;
        return since;
    }
    // Asked right before a step: whether it may be taken. Always afresh.
    bool mayGoOn() { return ask() == Since::Same; }
    // As last asked, nothing may be put over it any more. Held is no such
    // answer: the step is tried again.
    bool refuses() const { return since == Since::Changed || since == Since::CannotTell; }
    bool stickGone() const { return m_stickGone(); }
    // It went while ask() looked, so its Same says nothing.
    bool wentMeanwhile() const { return m_wentMeanwhile; }

    // The database is `its` now, by Seabass's own rename.
    void nowHolds(const ContentStamp &its) { m_before.front() = its; }
    // Its content, where the first look had to read it (ContentStamp).
    const std::optional<std::string> &wholeDatabase() const { return m_before.front().whole(); }
    // As last asked, another program has it to itself and may be writing it.
    bool databaseHeldNow() const { return m_databaseHeldNow; }
    // Whether it is seen to have been written since. Not where it cannot be
    // told.
    bool databaseWritten() { return sinceOf(0, StickDatabaseStamp::fileStamp(m_database, 100)) == Since::Changed; }
    // The logs still under their own names that are not of the database
    // there now: another program held it with no sharing and wrote it, and
    // the log is as it was before. One that program wrote is its own; one it
    // held at the first look may be. A program that shares the database may
    // still write to the log, so that one stays, too.
    // `sure` false: the logs that may be the older one or theirs.
    std::vector<fs::path> logsOfTheOlderOne(bool sure = true)
    {
        std::vector<fs::path> logs;
        if (!m_databaseWasHeld || !databaseWritten()) {
            return logs;
        }
        for (std::size_t i = 1; i < m_before.size(); ++i) {
            const fs::path log = beside(m_database, suffixOf(i));
            if (whereIs(i) == log && sidecarHasContent(log) && m_heldFirst[i] != sure && m_before[i].stamp.looked) {
                // Held for a moment, it is asked about again before the move.
                const Since one = sinceOfLog(log);
                if (one == Since::Same || one == Since::Held) {
                    logs.push_back(log);
                }
            }
        }
        return logs;
    }
    // The database, once it or a log of it is seen to be written by another
    // program, and each log that was: told of, that one is known to be theirs
    // when they write the database later (#517).
    std::vector<std::string> writtenByOthers()
    {
        std::vector<std::string> files{pathToUtf8(m_database)};
        for (std::size_t i = 1; i < m_before.size(); ++i) {
            if (sinceOf(i, lookAt(i)) == Since::Changed) {
                files.push_back(pathToUtf8(beside(m_database, suffixOf(i))));
            }
        }
        return files;
    }
    Since sinceOfLog(const fs::path &log)
    {
        const std::size_t i = log == beside(m_database, "-wal") ? 1 : 2;
        return sinceOf(i, lookAt(i));
    }
    // `side` goes by the name `aside` from here on.
    void movedAside(const fs::path &side, const fs::path &aside)
    {
        setAside.emplace_back(side, aside);
        // One that could not be looked at may look otherwise by its new name.
        const std::size_t i = side == beside(m_database, "-wal") ? 1 : 2;
        if (!m_before[i].stamp.looked) {
            m_before[i] = ContentStamp::of(whereIs(i), lookAt(i));
        }
    }
    std::string notLookedAt() const
    {
        return pathToUtf8(m_notLookedAt.filename()) + (m_mayBeWritten ? OpenAndMaybeWritten : " could not be looked at");
    }

    Since since = Since::Same;  // as last asked
    std::vector<std::pair<fs::path, fs::path>> setAside;

private:
    static const char *suffixOf(std::size_t i) { return i == 0 ? "" : i == 1 ? "-wal" : "-journal"; }
    fs::path whereIs(std::size_t i) const
    {
        const fs::path file = beside(m_database, suffixOf(i));
        const auto moved =
            std::find_if(setAside.begin(), setAside.end(), [&](const auto &names) { return names.first == file; });
        // Where it is now, unless there is a new one in its place.
        return moved != setAside.end() && !sidecarHasContent(file) ? moved->second : file;
    }
    StickDatabaseStamp::File lookAt(std::size_t i) const
    {
        const auto now = StickDatabaseStamp::fileStamp(whereIs(i), 100);
        // A program that only reads may leave an empty log.
        return i > 0 && now.looked && now.size == 0 ? StickDatabaseStamp::File{} : now;
    }
    std::vector<ContentStamp> look() const
    {
        // The logs first: one written before the look at the database differs
        // from its stamp then, and is not taken for the older one. A database
        // written alone leaves them as they were (#517).
        // Left open, here and in the save's own watches: a log written before
        // the first look at it, by a program that has the database with no
        // sharing and writes that only later. It looks like the older one.
        // SQLite shares its files, so no program that goes through it does so.
        // The same for one written over with as many bytes where its time does
        // not tell: on FAT under Windows it moves as that program closes it.
        // The database before them as well, without its content: one written
        // in between is not how it was, or a rollback would go over it (#523).
        const auto earlier = lookAt(0);
        std::vector<ContentStamp> now(3);
        for (const std::size_t i : {1, 2}) {
            now[i] = ContentStamp::of(whereIs(i), lookAt(i));
        }
        now[0] = ContentStamp::asBefore(earlier, whereIs(0), lookAt(0));
        return now;
    }
    Since sinceOf(std::size_t i, const StickDatabaseStamp::File &now)
    {
        ContentStamp &before = m_before[i];
        if (now.looked != before.stamp.looked) {
            return Since::CannotTell;
        }
        if (!now.looked) {
            return Since::Same;  // neither look says anything
        }
        if (!now.sameAsFarAsRead(before.stamp)) {
            return Since::Changed;
        }
        // Of a log nobody knows what it held: where the caller answers for
        // the database, a log let go of is taken as it is.
        static const ContentStamp::Known AsItIs = [](const std::string &) { return std::nullopt; };
        return before.contentSince(whereIs(i), now, i == 0 || !m_known ? m_known : AsItIs, m_pace);
    }
    Since compare()
    {
        Since found = Since::Same;
        for (std::size_t i = 0; i < m_before.size(); ++i) {
            const auto now = lookAt(i);
            const Since one = sinceOf(i, now);
            // Also one written already and not yet let go of.
            if (i == 0) {
                // Was held only with no sharing: one that shares it may still be using its log (#520).
                const bool noSharing = (now.present && !now.headRead
                                        && (m_pace ? m_pace->held(pathToUtf8(m_database)) : fileIsHeldOpen(pathToUtf8(m_database))))
                                       || (one == Since::Held && m_before.front().heldUnreadNow());
                m_databaseHeldNow = one == Since::Held || noSharing;
                m_databaseWasHeld = m_databaseWasHeld || noSharing;
            }
            if (one == Since::Changed) {
                return one;
            }
            if (one == Since::Held && found == Since::Same) {
                found = one;
            }
            if (one == Since::CannotTell) {
                found = one;
                m_notLookedAt = beside(m_database, suffixOf(i));
                m_mayBeWritten = m_before[i].mayBeWritten();
            }
        }
        return found;
    }

    fs::path m_database;
    std::function<bool()> m_stickGone;
    ContentStamp::Known m_known;
    bool m_wentMeanwhile = false;
    fs::path m_notLookedAt;
    bool m_mayBeWritten = false;  // that one
    bool m_databaseHeldNow = false;
    bool m_databaseWasHeld = false;  // at the first look, or when asked
    std::vector<bool> m_heldFirst;   // at the first look; a log also when it is known to be theirs
    std::vector<ContentStamp> m_before;  // last: look() reads the rest
    QuestionPace *m_pace = nullptr;      // within askAtPace() alone
};

using Since = SinceLooked::Since;

// Why a step was not taken while another program has a file open.
std::error_code heldOpen()
{
    return std::make_error_code(std::errc::device_or_resource_busy);
}

}  // namespace

void setSettleForPutBackHooksForTesting(std::function<void(const std::string &db)> during,
                                        std::function<void(const std::string &db)> after, bool fails,
                                        std::function<void(const std::string &db)> beforeOpen)
{
    settleHooks() = {std::move(during), std::move(after), fails, std::move(beforeOpen)};
}

PutBackPrepared settleForPutBack(const DatabasePutBack &putBack, std::string &failure,
                                 std::function<MayReplace()> &stillSame)
{
    forgetWhyNotWritten();
    const fs::path &target = putBack.target;
    const fs::path restored = beside(target, RestoredBesideSuffix);
    // What an earlier put-back a pull stopped left beside it goes now: a log
    // set aside, and the content to put back, whole or half written. Before the
    // replace, not after: a nearly full stick needs their room for it (#418).
    for (const fs::path &left : {beside(beside(target, "-wal"), SetAsideSuffix), beside(beside(target, "-journal"), SetAsideSuffix),
                                 restored, beside(restored, ".tmp-seabass-write")}) {
        std::error_code leftEc;
        if (existsAsWindowsSaysIt(longPathSafe(left), leftEc) && !putBack.stickGone()) {
            std::string why;
            if (!removeEntry(left, why)) {
                std::cerr << "put back: could not remove " << pathToUtf8(left) << ", left from before: " << why << '\n';
            }
        }
    }
    // From here to the caller's replace: what another program writes while
    // the content is written beside the database is not put anything over.
    const auto ready = [&] {
        const auto since = std::make_shared<SinceLooked>(putBack);
        stillSame = [since, target, &failure] {
            if (since->stickGone()) {
                return MayReplace::NotNow;
            }
            switch (since->ask()) {
            case Since::Changed:
                noteChangedByAnother(since->writtenByOthers());
                return MayReplace::Changed;
            case Since::CannotTell:
                failure = since->notLookedAt();
                return MayReplace::CannotTell;
            case Since::Held:
                return MayReplace::NotNow;
            case Since::Same:
                if (since->wentMeanwhile()) {
                    return MayReplace::NotNow;
                }
                break;
            }
            failure.clear();
            return MayReplace::Yes;
        };
        return since;
    };
    // After a look of its own here: what is written from then on shows there.
    const auto asLastSeen = [&] {
        std::string changed;
        if (!putBack.asLastSeen || putBack.asLastSeen(changed)) {
            return true;
        }
        failure = "could not write " + pathToUtf8(target) + lastReplaceNote() + (changed.empty() ? std::string() : ": " + changed);
        return false;
    };
    if (sidecarsWithContent(target).empty()) {
        // Also where the log went since the caller saw it: another program
        // that closes the database folds it in.
        ready();
        return asLastSeen() ? PutBackPrepared::Ready : PutBackPrepared::Failed;
    }
    std::error_code statusEc;
    const fs::file_status status = fs::status(longPathSafe(target), statusEc);
    // One that cannot be looked at has nothing to settle a log into either:
    // it is replaced with the log out of the way.
    const bool missing = status.type() == fs::file_type::not_found || !fs::status_known(status);
    if (!missing && status.type() != fs::file_type::regular) {
        // A folder in its place, say: the replace fails and says so.
        ready();
        return asLastSeen() ? PutBackPrepared::Ready : PutBackPrepared::Failed;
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
    // for one. Looked at before the hash: another program's write while it
    // is read is then seen as one, and its content not noted as Seabass's.
    // And before the folder is flushed, which can take a while: a program
    // that waited for SQLite's lock gets it as SQLite closes the file.
    // `beforeWait`: the look before a wait for a log another program had. That
    // log says nothing by itself; the database does, and a -wal, which SQLite
    // left empty. Asked after the new look, so no moment is between them.
    const auto settled = [&](SinceLooked *beforeWait = nullptr) {
        const auto since = ready();
        if (beforeWait && pulled()) {
            return PutBackPrepared::Failed;  // nobody's change
        }
        if (beforeWait && (beforeWait->databaseWritten() || sidecarHasContent(beside(target, "-wal")))) {
            noteChangedByAnother({pathToUtf8(target)});
            failure = "could not put " + pathToUtf8(target) + " back" + lastReplaceNote();
            return PutBackPrepared::Failed;
        }
        // SQLite does not flush the folder after removing its log. A pull
        // must not find that log again beside the older database.
        fsyncDirectoryContaining(pathToUtf8(target));
        if (observingDurableWrites() && !puttingBackOnThisThread()) {
            const auto whole = since->wholeDatabase() ? since->wholeDatabase() : undoWholeHashOfFile(target);
            if (whole && since->mayGoOn()) {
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
        why = putBack.damaged ? "it does not read" : "refused for a test";
    }
    // What is there is looked at before each step from here on, SQLite's
    // first: what another program writes is not put anything over.
    SinceLooked since(putBack);
    if (!asLastSeen()) {
        return PutBackPrepared::Failed;
    }
    // Every step below asks about all of these, whichever it takes, so each
    // is waited for while another program holds it.
    const std::vector<fs::path> asked{target, beside(target, "-wal"), beside(target, "-journal"),
                                      beside(beside(target, "-wal"), SetAsideSuffix),
                                      beside(beside(target, "-journal"), SetAsideSuffix)};
    // The database keeps its own log: what is on the stick stays whole. Not
    // where another program is seen to have written the database without it:
    // the log is of an older one then, and goes at the next put-back.
    const auto undoSetAside = [&] {
        std::error_code ec;
        const bool stillItsLog = !since.databaseWritten();
        for (const auto &[side, aside] : since.setAside) {
            if (stillItsLog && !sidecarHasContent(side)) {
                fs::rename(longPathSafe(aside), longPathSafe(side), ec);
            }
        }
        fs::remove(longPathSafe(restored), ec);
        fsyncDirectoryContaining(pathToUtf8(target));
    };
    const auto leftAsItIs = [&] {
        failure = "could not put " + pathToUtf8(target) + " back";
        if (since.since == Since::Changed) {
            noteChangedByAnother(since.writtenByOthers());
            failure += lastReplaceNote();
        } else {
            failure += ": " + since.notLookedAt();
            noteCouldNotLook();
        }
        // While it was held nothing could be set aside (#492).
        if (since.since == Since::Changed && !putBack.stickGone()) {
            const std::string reason = failure;
            for (const fs::path &log : since.logsOfTheOlderOne()) {
                std::error_code ec;
                // A virus scanner may have it for a moment.
                if (!retryWhileOpen(pathToUtf8(log), [&] {
                        if (const Since one = since.sinceOfLog(log); one != Since::Same) {
                            ec = heldOpen();
                            return one == Since::Changed;  // theirs now
                        }
                        fs::rename(longPathSafe(log), longPathSafe(beside(log, SetAsideSuffix)), ec);
                        return !ec;
                    })) {
                    std::cerr << "put back: could not set " << pathToUtf8(log) << " aside: " << ec.message() << '\n';
                    noteOlderLogStayed(pathToUtf8(log));
                }
            }
            for (const fs::path &log : since.logsOfTheOlderOne(false)) {
                noteOlderLogStayed(pathToUtf8(log), false);
            }
            // The wait for the log has forgotten why.
            noteChangedByAnother({pathToUtf8(target)});
            failure = reason;
        }
        undoSetAside();
        return PutBackPrepared::Failed;
    };
    const bool mayBeSettled = !missing && !putBack.damaged && !settleHooks().fails;
    if (mayBeSettled) {
        // SQLite would wait for another program's lock itself, and settle
        // what that one wrote and closed meanwhile: put back over, it would
        // be gone without a word. So it is looked at right before each try,
        // and SQLite is kept from one that is held; and once more when SQLite
        // has it open, before it reads: from then on nobody on Windows can
        // have it with no sharing. Left open: a write between that look and
        // SQLite's own lock, one while SQLite finds that it cannot read it,
        // and one between SQLite's close and the look in settled().
        const auto stillSameOnceOpen = [&] {
            if (!since.mayGoOn() || since.databaseHeldNow()) {
                return false;
            }
            // SQLite empties or removes the logs it settles. Noted here, not
            // before the open: that writes nothing, and a database SQLite
            // never got into would count as one that may have been written,
            // be waited for again and be said to hold what this wrote (#523).
            for (const char *suffix : {"", "-wal", "-journal"}) {
                noteMayBeWritten(pathToUtf8(beside(target, suffix)));
            }
            return true;
        };
        // Who has each file open is asked at the pace of this wait (#541).
        // A pass that went by an earlier answer and found nothing held asks
        // all of it again before it acts: whatever it does, it does on
        // answers of that moment. (A file found held gives Held.)
        QuestionPace pace;
        const auto until = paceNow() + std::chrono::seconds(2);
        while (true) {
            const int fromMemory = pace.answersFromMemory();
            if (since.askAtPace(pace) != Since::Held && pace.answersFromMemory() != fromMemory) {
                since.ask();
            }
            if (pulled()) {
                return PutBackPrepared::Failed;
            }
            if (since.refuses()) {
                return leftAsItIs();
            }
            // Also where its time tells that nothing was written yet.
            if (since.since == Since::Held || since.databaseHeldNow()) {
                why = "another program has it open";
            } else {
                if (settleHooks().beforeOpen) {
                    settleHooks().beforeOpen(pathToUtf8(target));
                }
                SettleTry last;
                std::optional<SinceLooked> beforeWait;
                if (settleSidecarsInPlace(target, why, &last, stillSameOnceOpen, [&] {
                        if (!beforeWait) {
                            beforeWait.emplace(putBack);
                        }
                    })) {
                    return settled(beforeWait ? &*beforeWait : nullptr);
                }
                if (last.mayHaveWritten) {
                    since = SinceLooked(putBack);
                }
                if (last.mayHaveWritten || !last.busy) {
                    break;
                }
            }
            if (paceNow() >= until) {
                break;
            }
            paceSleep(std::chrono::milliseconds(25));
        }
    }
    if (pulled()) {
        return PutBackPrepared::Failed;
    }
    // Settled in a copy on this computer, which no other program holds. Put
    // over the database it says what the log beside it says once more, and
    // after that it does not need the log: whole at every step (#418). Where
    // a reader let only part of the log into the database, the names below
    // changing one after the other are not.
    if (mayBeSettled) {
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
            // A program that has it to itself is why most of the time. Asked
            // now: it may have let go by the next step.
            since.ask();
            copyWhy = e.what();
        }
        if (copyWhy.empty()) {
            std::error_code ec;
            // Before the question, not between it and the rename: it may be
            // read whole.
            const auto its = ContentStamp::of(restored);
            bool ended = retryWhileOpen(pathToUtf8(target), [&] {
                if (!since.mayGoOn()) {
                    ec = heldOpen();
                    return since.refuses();
                }
                fs::rename(longPathSafe(restored), longPathSafe(target), ec);
                if (!ec) {
                    noteMayBeWritten(pathToUtf8(target));
                    since.nowHolds(its);
                }
                return !ec;
            }, asked);
            if (since.refuses()) {
                return leftAsItIs();
            }
            if (ended) {
                fsyncDirectoryContaining(pathToUtf8(target));
                // Also where no log is left that is asked about below.
                if (!since.mayGoOn() && since.refuses()) {
                    return leftAsItIs();
                }
                for (const fs::path &side : sidecarsWithContent(target)) {
                    ended = ended && retryWhileOpen(pathToUtf8(side), [&] {
                        if (!since.mayGoOn()) {
                            copyWhy = heldOpen().message();
                            return since.refuses();
                        }
                        noteMayBeWritten(pathToUtf8(side));
                        return removeEntry(side, copyWhy);
                    }, asked);
                    if (since.refuses()) {
                        return leftAsItIs();
                    }
                }
                if (ended) {
                    return settled();
                }
                fsyncDirectoryContaining(pathToUtf8(target));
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
        // It stays as it is, so whose it is by now decides about the log
        // beside it: the other program may have written it meanwhile.
        const auto letGo = [&] { return since.ask() != Since::Held && !since.databaseHeldNow(); };
        if (!letGo()) {
            (void)retryWhileOpen(pathToUtf8(target), letGo, asked);
            since.ask();
        }
        if (since.since == Since::Changed) {
            return leftAsItIs();
        }
        std::error_code ec;
        fs::remove(longPathSafe(restored), ec);
        return PutBackPrepared::Failed;
    }
    since.ask();
    if (since.refuses()) {
        return leftAsItIs();
    }
    // The save watches the libraries while it waits, and may see the write
    // first: the wait ends then with the last answer here still Held.
    const auto refused = [&](bool ended) {
        if (!ended && since.since == Since::Held) {
            since.ask();
        }
        return since.refuses();
    };
    // Looked at again: SQLite's attempt may have removed one already.
    for (const fs::path &side : sidecarsWithContent(target)) {
        const fs::path aside = beside(side, SetAsideSuffix);
        std::error_code ec;
        const bool ended = retryWhileOpen(pathToUtf8(side), [&] {
            if (!since.mayGoOn()) {
                ec = heldOpen();
                return since.refuses();
            }
            fs::rename(longPathSafe(side), longPathSafe(aside), ec);
            if (!ec) {
                noteMayBeWritten(pathToUtf8(side));
            }
            return !ec;
        }, asked);
        if (refused(ended)) {
            return leftAsItIs();
        }
        if (!ended) {
            failure = "could not set " + pathToUtf8(side.filename()) + " aside to put " + pathToUtf8(target)
                      + " back: " + ec.message();
            undoSetAside();
            return PutBackPrepared::Failed;
        }
        since.movedAside(side, aside);
    }
    // On the stick before the database is: a pull must not find the log
    // still under its own name beside the database put back.
    fsyncDirectoryContaining(pathToUtf8(target));
    std::error_code ec;
    const bool ended = retryWhileOpen(pathToUtf8(target), [&] {
        if (!since.mayGoOn()) {
            ec = heldOpen();
            return since.refuses();
        }
        fs::rename(longPathSafe(restored), longPathSafe(target), ec);
        if (!ec) {
            noteMayBeWritten(pathToUtf8(target));
        }
        return !ec;
    }, asked);
    if (refused(ended)) {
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
    for (const auto &[side, aside] : since.setAside) {
        std::string removeWhy;
        if (!removeEntry(aside, removeWhy)) {
            std::cerr << "put back: could not remove " << pathToUtf8(aside) << ": " << removeWhy << '\n';
        }
    }
    return PutBackPrepared::Written;
}

}  // namespace seabass::infrastructure
