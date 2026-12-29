// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace seabass::infrastructure
{

// Who has a file open, as Windows tells it (#520). On FAT and exFAT a
// program that writes its library while it keeps it open leaves the file's
// time as it was until it lets go, so a time that stayed says nothing while
// another program has the file. Asking costs nobody anything: the question
// opens the file for its attributes only, shared with everybody.
struct FileHolders {
    enum class Answer {
        Nobody,
        // Another program, and maybe Seabass too.
        Others,
        // Only Seabass itself.
        OnlyUs,
        // Windows gave no answer: an older system, Wine, a network drive, a
        // folder, a file that is not there.
        CannotTell,
    };
    Answer answer = Answer::CannotTell;
    // The other programs: process id, and the name to show for it, empty
    // where Windows did not give it (another user's program, an elevated one).
    std::vector<std::pair<std::uint32_t, std::string>> others;
    // Windows gave no answer, and this is what the open shared with nobody
    // found in a HeldOpenQuestion: who has it in that instant, not whether a
    // program that opens it later moves its time.
    bool byOneLook = false;
};

// Whether a write by another program shows in the time of the file these
// were told of: nobody else has it, as Windows itself says.
inline bool timeCountsBy(const FileHolders &holders)
{
    return !holders.byOneLook && (holders.answer == FileHolders::Answer::Nobody || holders.answer == FileHolders::Answer::OnlyUs);
}

// Asks once and never waits. Off Windows it is Nobody, unless the test hook
// answers. Within a HeldOpenQuestion a file the system can't tell about is
// as that question's one look found it.
FileHolders whoHasOpen(const std::string &path);

// Whether who has it open is asked about `path`: a library's own file or a
// log beside one. Songs and analysis files are many, and the question takes
// time.
bool asksWhoHasOpen(const std::string &path);

// The other program by name, where Windows gave the name of each one that
// has the file and they are all the same program; else "another program".
std::string holderName(const FileHolders &holders);

// The name to show for the program at `image`: "rekordbox", "Engine DJ",
// "Mixxx", or the name of the file without its extension.
std::string programNameOfImage(const std::string &image);

// Whether a write by another program shows in the time of `path`: not for a
// library file another program has open, nor where that can't be told.
bool mayTrustTimeOf(const std::string &path);

// fileIsHeldOpen() for a library file: by whoHasOpen(), never by an open
// shared with nobody. Can't tell counts as held, but for a folder or a file
// that is not there, which nobody can have open. `told`: that answer, so
// that the holder's name takes no second question (#541).
bool fileIsHeldOpenByAnswer(const std::string &path, std::optional<FileHolders> *told = nullptr);

// Whether anybody has `path` open, Seabass included, for the one question a
// person waits for: as fileIsHeldOpen(), but where the system can't tell,
// within a HeldOpenQuestion, the open shared with nobody: once for a file it
// finds free, again after a while for one it finds held. `told`: where it
// asked whoHasOpen(), the answer; left empty where it did not.
bool fileIsHeldOpenForAPerson(const std::string &path, std::optional<FileHolders> *told = nullptr);

// One question a person waits for: a save or an Undo. Within it, a library
// file the system can't tell about is looked at with the open that shares
// it with nobody (fileIsHeldOpenForAPerson()), and that answer stays for the
// rest of the question, for whether it is held; its time still does not
// count by it. A file that look found free is looked at once in the
// question and stays free: that open keeps any program from opening the
// file in that instant, and one that opens the library then can get it
// read-only. A file found held is looked at again while the person waits
// on, at most every LookAgainAfter, where that open is refused and holds
// nothing: a save then goes on once the program lets go. It is never asked
// from a loop: everywhere else a file that can't be told about counts as
// held, and its content, not its time, tells whether it changed.
// Per thread; questions nest.
class HeldOpenQuestion
{
public:
    HeldOpenQuestion();
    ~HeldOpenQuestion();
    HeldOpenQuestion(const HeldOpenQuestion &) = delete;
    HeldOpenQuestion &operator=(const HeldOpenQuestion &) = delete;

    static constexpr std::chrono::seconds LookAgainAfter{2};
    struct Look {
        bool held = false;
        std::chrono::steady_clock::time_point at;
    };

    // The question this one is asked within, if any.
    const HeldOpenQuestion *outer() const { return m_outer; }
    // What the last look found, by normalizedPathKey.
    const std::map<std::string, Look> &looked() const { return m_looked; }

private:
    friend bool fileIsHeldOpenForAPerson(const std::string &path, std::optional<FileHolders> *told);
    HeldOpenQuestion *m_outer;
    std::map<std::string, Look> m_looked;
};

// Today's look, before the question to Windows: open `path` shared with
// nobody, which fails while anybody has it open, Seabass included. Off
// Windows always false. Counted by opensWithoutSharing().
bool openWithoutSharingRefused(const std::string &path);

// The same open, where it can also fail for another reason than sharing: then
// it does not tell whether anybody has the file. One that is not there,
// nobody has. A damaged one is Free: no wait and no other look would tell
// more, and a person may have said yes to replacing it (#295). Off Windows
// always Free, unless a test hook answers.
enum class OpenAlone { Free, Refused, CannotTell };
OpenAlone openWithoutSharing(const std::string &path);

// Asked right after a read of `path` failed: whether that was for want of
// sharing, another program having it open with no sharing for reading. Not
// where it opens now while a program that shares it has it: the read failed
// otherwise (a bad block, a byte range lock, a file that shrinks). Where it
// opens now and nobody has it, or that can't be told, the program may have
// let go since the read: yes, as before #520. The open is the one
// SharedReadStream makes, shared with everybody, so it is in nobody's way.
// The test hook fileIsUnreadableForTesting() counts as that refusal.
bool readRefusedForSharing(const std::string &path);

// How many opens shared with nobody this process made of library files
// (asksWhoHasOpen()), for tests.
std::uint64_t opensWithoutSharing();

// Answers for whoHasOpen() where it returns a value.
std::function<std::optional<FileHolders>(const std::string &path)> &whoHasOpenForTesting();

// Answers for openWithoutSharingRefused() where it returns a value: whether
// that open was refused. Still counted by opensWithoutSharing().
std::function<std::optional<bool>(const std::string &path)> &openWithoutSharingForTesting();

// The Windows error openWithoutSharing() fails with for `path`; 0: none.
std::function<std::uint32_t(const std::string &path)> &openWithoutSharingErrorForTesting();

// Whether this Windows error says that the file or the disk is damaged, not
// that something is in the way.
bool isDamageError(std::uint32_t windowsError);

}  // namespace seabass::infrastructure
