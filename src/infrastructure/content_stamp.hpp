// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "application/path_key.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/question_pace.hpp"
#include "infrastructure/undo_fingerprint.hpp"

namespace seabass::infrastructure
{

// Said of a file ContentStamp::mayBeWritten() is so for, after its name.
inline constexpr const char *OpenAndMaybeWritten = " was open in another program and may have been changed";

// What a file on the stick held, for the question right before it is
// replaced: whether another program wrote it since. Its size, time and
// first bytes tell, except while its time may hide a write
// (timeMayHideAWrite(), #492): a commit in WAL mode can leave those three as
// they were. Only then is the whole file read, now and at the question. It
// was written a moment ago then, so it mostly comes from the system's
// memory.
//
// Nor while another program has a library file open (#520): on FAT and exFAT
// under Windows what it writes gets its time only once it lets go, however
// long that takes. Then the whole file is read too, and while that program
// still has it the answer is Held even where nothing changed: it may still
// write. Where Windows can't say who has the file, its content tells, and
// the same content is the same.
//
// Left open: a write in the same step while the question's own read runs, if
// the step isn't over by its end, or between that and the replace or the
// removal.
//
// Where a program had the file open with no sharing at the first look, and
// its time may hide a write, nothing says whether the first content there is
// to read is still the one from that look (#543). The caller may know it
// (`Known`); otherwise the answer is CannotTell from then on
// (mayBeWritten()).
//
// Held is taken for Same by the callers that only note what a file held
// (SaveContext's sinceNoted() and its wait watch): the replace itself still
// asks, and waits.
class ContentStamp
{
public:
    // Held: another program has it open with no sharing, so what it holds
    // cannot be told yet, or has it open at all where its time does not
    // count (#520). To ask again, and not to replace it now: that program may
    // write and close it before the replace.
    enum class Since { Same, Changed, CannotTell, Held };

    // Whether a file that holds `whole` (SHA-256, hex) is as it was before
    // another program had it. None where nothing says so: its content is
    // taken as it is then.
    using Known = std::function<std::optional<bool>(const std::string &whole)>;

    ContentStamp() = default;
    static ContentStamp of(const std::filesystem::path &file)
    {
        ContentStamp stamp;
        stamp.stamp = StickDatabaseStamp::fileStamp(file, 100);
        stamp.readIfHidden(file);
        return stamp;
    }
    // `is` was stamped already, just now.
    static ContentStamp of(const std::filesystem::path &file, StickDatabaseStamp::File is)
    {
        ContentStamp stamp;
        stamp.stamp = std::move(is);
        stamp.readIfHidden(file);
        return stamp;
    }

    // The same for a file that is no library: where its time is well ahead of
    // the clock, any write from here on gives it another one, and it is not
    // read. One that is damaged could not be (#585).
    static ContentStamp byTimeAhead(const std::filesystem::path &file, StickDatabaseStamp::File is)
    {
        if (!is.looked || !is.present || !timeIsWellAhead(is.modified) || !mayTrustTimeOf(pathToUtf8(file))) {
            return of(file, std::move(is));
        }
        ContentStamp stamp;
        stamp.stamp = std::move(is);
        return stamp;
    }

    // As it was at `earlier`, its stamp from before the logs beside it were
    // looked at, where it was written since: that write is asked about as any
    // later one then, and not taken for how it was. As it is now otherwise.
    static ContentStamp asBefore(const StickDatabaseStamp::File &earlier, const std::filesystem::path &file,
                                 StickDatabaseStamp::File is)
    {
        if (!earlier.looked || !is.looked || is.sameAsFarAsRead(earlier)) {
            return of(file, std::move(is));
        }
        ContentStamp stamp;
        stamp.stamp = earlier;
        stamp.m_writtenSince = true;
        // By whoever wrote it: at either look, as it may have been let go of.
        stamp.m_held = (earlier.present && !earlier.headRead) || (is.present && !is.headRead);
        stamp.m_heldUnshared = stamp.m_held;
        return stamp;
    }
    // Whether it was, so that a log looked at in between may be of either.
    bool writtenSince() const { return m_writtenSince; }

    // A file that holds `whole` (hex; empty when not known), nothing read.
    static ContentStamp holding(StickDatabaseStamp::File is, const std::string &whole)
    {
        ContentStamp stamp;
        stamp.stamp = std::move(is);
        stamp.m_hidden = stamp.stamp.looked && stamp.stamp.present && timeMayHideAWrite(stamp.stamp.modified);
        if (!whole.empty()) {
            stamp.m_whole = whole;
        }
        return stamp;
    }

    // `told`, by normalizedPathKey(): times well ahead of the clock that were
    // seen for long enough that any write since moved them (TimeTells). Where
    // the time of `file` is one, no content is asked for while it stays well
    // ahead.
    void goByTimesAhead(const std::map<std::string, std::filesystem::file_time_type> &told, const std::filesystem::path &file)
    {
        if (!told.empty() && stamp.present) {
            const auto its = told.find(application::normalizedPathKey(pathToUtf8(file)));
            m_tellsAhead = its != told.end() && its->second == stamp.modified;
        }
    }

    // Whether the content of `file` is still this, where `now`, its stamp
    // taken just now, is the same as far as it goes. Reads nothing once the
    // time tells.
    // `pace`: a waiting loop's (#541). Who has the file open is asked at its
    // pace then: an answer that another program has it may be one of up to
    // QuestionPace::Every ago, and gives Held or what the content says, as a
    // fresh one would; one that nobody has it is always of this question.
    // Without one, every call asks.
    Since contentSince(const std::filesystem::path &file, const StickDatabaseStamp::File &now, const Known &known = {},
                       QuestionPace *pace = nullptr)
    {
        m_unreadNow = false;
        if (m_mayBeWritten) {
            return Since::CannotTell;
        }
        if (!now.present) {
            return Since::Same;
        }
        const bool asked = asksWhoHasOpen(pathToUtf8(file));
        const FileHolders holders = !asked ? FileHolders{FileHolders::Answer::Nobody, {}}
                                    : pace ? pace->holders(pathToUtf8(file))
                                           : whoHasOpen(pathToUtf8(file));
        const FileHolders::Answer who = holders.answer;
        const bool timeCounts = timeCountsBy(holders);
        if (!m_hidden && timeCounts) {
            return asked ? stillAs(file, now) : Since::Same;
        }
        if (!m_hidden && !m_whole) {
            // Its time counted at the look, and nothing was read: what it
            // held then can't be had any more.
            return Since::Held;
        }
        if (timeCounts && m_tellsAhead && timeIsWellAhead(now.modified)) {
            return asked ? stillAs(file, now) : Since::Same;
        }
        // Asked before the read: a write while it runs then has a later time.
        bool stillHidden = timeMayHideAWrite(now.modified);
        auto whole = undoWholeHashOfFile(file);
        if (!whole && (pace ? pace->held(pathToUtf8(file)) : fileIsHeldOpen(pathToUtf8(file)))) {
            // With no sharing only where the open itself was refused for it:
            // a read that failed otherwise says nothing of the sharing.
            m_unreadNow = readRefusedForSharing(pathToUtf8(file));
            return Since::Held;
        }
        if (whole && stillHidden && !timeMayHideAWrite(now.modified)) {
            // A long read outlasted the step: read again, a write during the
            // first one shows now, and one from here on moves the time.
            stillHidden = false;
            whole = undoWholeHashOfFile(file);
        }
        const auto after = StickDatabaseStamp::fileStamp(file, 100);
        if (whole && m_held && after.sameAsFarAsRead(now)) {
            // Held then and let go now. Where its time would show a write, or
            // the caller knows the content, it is the one to go by: refusing
            // would leave every file a virus scanner had open for a moment as
            // a failed save left it.
            if (m_heldInStep && !(known && known(*whole).value_or(true))) {
                m_mayBeWritten = true;
                return Since::CannotTell;
            }
            m_whole = whole;
            m_held = false;
            m_heldUnshared = false;
        }
        if (!whole || !m_whole || !after.looked) {
            return Since::CannotTell;
        }
        if (*whole != *m_whole || !after.sameAsFarAsRead(now)) {
            return Since::Changed;
        }
        // Still by content while its time does not count: a write from here
        // on, by the program that has it, may leave the time too.
        m_hidden = stillHidden || !timeCounts;
        // The same so far: the program that has it may still write.
        return who == FileHolders::Answer::Others ? Since::Held : Since::Same;
    }

    // Its content was asked for and could not be had, the open refused for
    // want of sharing: another program had it open with no sharing. Not
    // where the read failed otherwise while one that shares it had it (#520).
    bool wasHeld() const { return m_heldUnshared; }
    // Held at that look, and its time may hide a write from before it is let
    // go of: contentSince() asks its `known` then.
    bool heldInStep() const { return m_heldInStep; }
    // Held at the first look and let go of since, and it is not known whether
    // it was written in between (#543).
    bool mayBeWritten() const { return m_mayBeWritten; }
    // As last asked, Held since its content could not be read, the open
    // refused for want of sharing: another program has it with no sharing.
    // Not where one that shares it only keeps its time from counting, nor
    // where the read failed otherwise (#520).
    bool heldUnreadNow() const { return m_unreadNow; }

    // The SHA-256 (hex) of all of it, where it was read.
    const std::optional<std::string> &whole() const { return m_whole; }

    StickDatabaseStamp::File stamp;

private:
    // Once nobody has it open: `now` is from before that was asked. A program
    // that let go in between moved the time only then (#577), so it is
    // looked at again. From here on a write takes an open, a write and a
    // close before the replace.
    static Since stillAs(const std::filesystem::path &file, const StickDatabaseStamp::File &now)
    {
        const auto after = StickDatabaseStamp::fileStamp(file, 100);
        if (!after.looked) {
            return Since::CannotTell;
        }
        return after.sameAsFarAsRead(now) ? Since::Same : Since::Changed;
    }
    void readIfHidden(const std::filesystem::path &file)
    {
        m_hidden = stamp.looked && stamp.present && (timeMayHideAWrite(stamp.modified) || !mayTrustTimeOf(pathToUtf8(file)));
        if (!m_hidden) {
            return;
        }
        m_whole = undoWholeHashOfFile(file);
        m_held = !m_whole && fileIsHeldOpen(pathToUtf8(file));
        m_heldUnshared = m_held && readRefusedForSharing(pathToUtf8(file));
        m_heldInStep = m_held && timeMayHideAWrite(stamp.modified);
        // Written while it was read: what was read is of neither state.
        if (m_whole && !StickDatabaseStamp::fileStamp(file, 100).sameAsFarAsRead(stamp)) {
            m_whole.reset();
        }
    }

    bool m_writtenSince = false;
    bool m_hidden = false;
    // Unread and held: its first content is taken once it is let go of.
    bool m_held = false;
    // Of those, the read refused for want of sharing (wasHeld()).
    bool m_heldUnshared = false;
    // Of those, its time may hide a write from before it was let go of.
    bool m_heldInStep = false;
    bool m_mayBeWritten = false;
    bool m_unreadNow = false;
    bool m_tellsAhead = false;
    std::optional<std::string> m_whole;
};

}  // namespace seabass::infrastructure
