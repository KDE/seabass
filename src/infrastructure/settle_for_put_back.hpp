// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <string>

#include "infrastructure/content_stamp.hpp"
#include "infrastructure/durable_file_write.hpp"

namespace seabass::infrastructure
{

// A database about to be put back over the one on the stick, by Undo Last
// Save (#413) or by the rollback of a save that failed (#418). SQLite never
// checks that a -wal or a hot -journal belongs to the database beside it:
// with the older database in place and the newer one's log still there, a
// pull leaves a mix the next program to open it makes permanent. So the log
// is settled into its own database first: by SQLite in place, or, while
// another program reads the database and SQLite may not, in a copy on this
// computer that is then put over it.
struct DatabasePutBack
{
    std::filesystem::path target;
    // The stick is away: nothing more is written to it.
    std::function<bool()> stickGone;
    // Writes the content to put back durably to this path, beside `target`.
    std::function<bool(const std::string &path)> writeTo;
    // The SHA-256 (hex) of that content, for the save's notes of its own
    // writes. Empty for a rollback, which notes none.
    std::function<std::string()> contentHash;
    // Asked once, after the first look here and before SQLite is let at the
    // database, also where there is no log to settle: whether it is still as
    // the caller last saw it, waiting for a program that has it open. False,
    // and the reason, and nothing is touched. None where the caller has not
    // looked (#500).
    std::function<bool(std::string &why)> asLastSeen;
    // The database does not read, and the person said to replace it all the
    // same (#428). SQLite is not let at it, nor is a copy tried: neither could
    // settle a log into it, and SQLite would only give it a new time, which
    // for a file that does not read tells nothing for seconds (#517).
    bool damaged = false;
    // By normalizedPathKey(), files here that do not read and whose time, as
    // given, tells although it is ahead of the clock (TimeTells).
    std::map<std::string, std::filesystem::file_time_type> timeTells;
    // Whether what the database holds is known, for one another program had
    // open with no sharing at the first look (#543). None: it is not.
    ContentStamp::Known known;
};

enum class PutBackPrepared {
    // Nothing SQLite would replay is beside it: replace it now, with
    // `stillSame` as the guard of that replace.
    Ready,
    // The log could not be settled either way, so it was set aside and the
    // content has been put in place already.
    Written,
    // Neither could be done (`failure`), and the database has its own log
    // beside it as before. Also when another program changed the database
    // while the content was written beside it (noteChangedByAnother()): it
    // stays as that program left it.
    Failed,
};

// `stillSame`, set with Ready, is for the replace that follows, asked right
// before it: writing the whole older database beside the one on the stick
// takes seconds on a slow stick, and what another program writes meanwhile
// is not put anything over. It then says Changed and has told
// noteChangedByAnother(), or NotNow with the reason in `failure`, which has
// to live as long as it does. It goes by size, time and first bytes, and by
// the whole content while the time may hide a write (ContentStamp, #492):
// another time on the same bytes counts as changed.
PutBackPrepared settleForPutBack(const DatabasePutBack &putBack, std::string &failure,
                                 std::function<MayReplace()> &stillSame);

// What a pull may leave beside a database halfway through `Written`: its
// log under this name, and the content to put back under the other. SQLite
// reads neither, nor does any scan of Seabass. The next put-back of that
// database removes them.
inline constexpr const char *SetAsideSuffix = ".seabass-aside";
inline constexpr const char *RestoredBesideSuffix = ".seabass-restored";

// Tests: `during` runs before SQLite opens the database, `after` once it is
// settled; with `fails` the settling refuses, as SQLite or a missing
// SQLCipher would. `beforeOpen` runs between the last look at the database
// and SQLite's open.
void setSettleForPutBackHooksForTesting(std::function<void(const std::string &db)> during,
                                        std::function<void(const std::string &db)> after, bool fails,
                                        std::function<void(const std::string &db)> beforeOpen = {});

}  // namespace seabass::infrastructure
