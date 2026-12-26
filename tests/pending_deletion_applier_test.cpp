// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cassert>
#include <chrono>
#include <set>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>
#include <vector>

#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using namespace seabass::infrastructure::cleanup;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

void touch(const fs::path &path)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "audio data";
}

void writeLongPathFile(const fs::path &path, const std::string &content)
{
    // std::ofstream takes the path as given and cannot reach one past
    // MAX_PATH, so this goes through the prefixed path.
    fs::path full = seabass::infrastructure::longPathSafe(path);
#if defined(_WIN32)
    FILE *f = _wfopen(full.c_str(), L"wb");  // narrow-ok: the wide CRT call; path::c_str() is wchar_t* here
#else
    FILE *f = std::fopen(full.c_str(), "wb");  // narrow-ok: POSIX branch; path::c_str() is the native UTF-8 char* here
#endif
    assert(f != nullptr);
    std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
}

// Makes an existing file genuinely undeletable for as long as it is
// alive, and releases it on destruction.
//
// The mechanism has to differ by platform, because what stops a delete
// differs. On POSIX, removing a name is a write to the parent directory,
// so clearing that directory's write bit is enough -- and holding the
// file open would not help, since unlink() happily removes an open file.
// On Windows the opposite holds: a directory's permissions do not gate
// deleting the files inside it (and std::filesystem::permissions there
// only reaches the read-only attribute anyway, which fs::remove is free
// to clear), while a handle opened without FILE_SHARE_DELETE does block
// it. That is also the case this code path exists to survive in the
// first place -- a track still held open by rekordbox or a player.
class UndeletableFile
{
public:
    explicit UndeletableFile(const fs::path &filePath) : m_filePath(filePath)
    {
#if defined(_WIN32)
        m_handle = ::CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        assert(m_handle != INVALID_HANDLE_VALUE);
#else
        fs::permissions(filePath.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
#endif
    }

    ~UndeletableFile()
    {
#if defined(_WIN32)
        if (m_handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(m_handle);
        }
#else
        std::error_code ec;
        fs::permissions(m_filePath.parent_path(), fs::perms::owner_all, ec);
#endif
    }

    UndeletableFile(const UndeletableFile &) = delete;
    UndeletableFile &operator=(const UndeletableFile &) = delete;

private:
    fs::path m_filePath;
#if defined(_WIN32)
    HANDLE m_handle = INVALID_HANDLE_VALUE;
#endif
};

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

PendingDeletion makeEntry(const std::string &filePath, const std::string &backupId = "backup-1")
{
    PendingDeletion e;
    e.format = "rekordbox";
    e.filePath = filePath;
    // Its own title, so two entries are telling apart: an outcome
    // carrying the WRONG entry (a stale loop variable, a mis-indexed
    // copy) is invisible while every entry reads the same, and the page
    // shows this title beside the file it is about to delete.
    e.title = "Track for " + pathToUtf8(pathFromUtf8(filePath).filename());
    e.artist = "Some Artist";
    e.backupId = backupId;
    return e;
}

// Counts over a collection, checked as a property rather than one
// number at a time: #7's own lens, and the one that found
// fillMissingDurations(). Every outcome names an entry that went in,
// no entry is acted on twice, and a run that was not cancelled reports
// on all of them. A single count says nothing about any of that -- an
// entry silently skipped and an entry counted twice both leave it
// looking right.
std::string keyOf(const PendingDeletion &entry)
{
    return entry.title + "|" + entry.filePath;
}

void everyEntryReportedOnce(const std::vector<PendingDeletion> &given,
                            const std::vector<PendingDeletionOutcome> &outcomes, bool cancelled)
{
    std::multiset<std::string> in;
    for (const auto &entry : given) {
        in.insert(keyOf(entry));
    }
    std::multiset<std::string> out;
    for (const auto &outcome : outcomes) {
        out.insert(keyOf(outcome.entry));
    }
    for (const auto &key : out) {
        assert(in.count(key) >= out.count(key) && "an outcome names an entry that was never handed in");
    }
    if (cancelled) {
        // Stopping early is the point of a cancel, so the count is free
        // to be short -- but the run goes through the list in order and
        // stops, so what came back must be the FIRST entries and nothing
        // else. Without this, an applier that skipped the first file and
        // deleted the second would satisfy "reported no more than it was
        // given", which is the shape a cancel is most likely to get
        // wrong.
        assert(outcomes.size() <= given.size() && "a cancelled run reports on the files it reached, never more");
        for (std::size_t i = 0; i < outcomes.size(); ++i) {
            assert(keyOf(outcomes[i].entry) == keyOf(given[i])
                   && "a cancelled run reports on the entries it reached, in the order it was given them");
        }
        return;
    }
    if (in != out) {
        std::cerr << "outcomes do not add up: " << given.size() << " in, " << outcomes.size() << " out\n";
        for (const auto &key : in) {
            if (out.count(key) != in.count(key)) {
                std::cerr << "  " << key << ": handed in " << in.count(key) << ", reported " << out.count(key)
                          << "\n";
            }
        }
    }
    assert(in == out && "every entry handed in comes back with exactly one outcome");
}

}  // namespace

int main()
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_pending_deletion_applier_test";
    // Not fs::remove_all: case 4 builds a tree past MAX_PATH, and
    // remove_all never returns on one (see infrastructure/long_paths.hpp),
    // so one interrupted run would hang every later run of this file.
    seabass::infrastructure::removeTreeBestEffort(root);
    fs::create_directories(root);
    fs::create_directories(root / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)
    fs::path manifestPath = root / "Seabass" / "orphaned" / "pending-deletions.jsonl";

    // A real file on disk is actually deleted, and cleared from the
    // manifest -- this is the one place in the app that permanently
    // destroys real audio content, so this is the test that matters
    // most: the file must genuinely be gone afterward, not just
    // reported as gone.
    {
        fs::remove(manifestPath);
        fs::path filePath = root / "orphaned.mp3";
        touch(filePath);
        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(filePath)));

        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(filePath));  // genuinely gone from disk
        assert(manifest.list().empty());  // and cleared from the manifest
        std::cout << "case 1 (real file: actually deleted from disk, cleared from manifest) OK\n";
    }

    // A file already gone from disk (e.g. removed by hand since the
    // manifest entry was recorded) is treated as done, not an error --
    // still cleared from the manifest, since there's nothing left to
    // delete.
    {
        fs::remove(manifestPath);
        fs::path filePath = root / "already_gone.mp3";
        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(filePath)));
        assert(!fs::exists(filePath));  // never created

        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::AlreadyAbsent);
        assert(manifest.list().empty());
        std::cout << "case 2 (already-absent file: treated as done, cleared from manifest) OK\n";
    }

    // A file that exists but can't actually be deleted fails, and --
    // critically -- stays in the manifest so a later pass can retry it,
    // rather than being silently forgotten.
    {
        fs::remove(manifestPath);
        fs::path lockedDir = root / "locked";
        fs::create_directories(lockedDir);
        fs::path filePath = lockedDir / "cant_delete.mp3";
        touch(filePath);

        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(filePath)));

        std::vector<PendingDeletionOutcome> outcomes;
        std::vector<PendingDeletion> given;
        bool stillThere = false;
        {
            UndeletableFile blocked(filePath);
            given = manifest.list();
            outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
            stillThere = fs::exists(filePath);  // genuinely untouched, while still blocked
        }
        // Checked out here, not inside: an assert aborts, an abort skips
        // ~UndeletableFile, and the 0500 directory it leaves behind
        // outlives the run -- removeTreeBestEffort() reads no error
        // code and never chmods, so the next run cleans up around it in
        // silence.
        everyEntryReportedOnce(given, outcomes, false);
        assert(stillThere);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Failed);
        assert(!outcomes[0].failureReason.empty());
        // The reason has to say something. fs::remove returns false without
        // setting its error_code when there was simply nothing to remove,
        // and passing that through unchecked reported the failure as
        // "The operation completed successfully". Compared against a
        // default-constructed error_code rather than against that English
        // text, because the text is localised -- on this machine it comes
        // back as "De bewerking is voltooid".
        assert(outcomes[0].failureReason != std::error_code().message());
        assert(fs::exists(filePath));
        assert(manifest.list().size() == 1);  // stays in the manifest for a future retry
        std::cout << "case 3 (undeletable file: fails safely, stays in the manifest for retry) OK\n";
    }

    // A track under a path past MAX_PATH is really deleted, and reported
    // as Deleted rather than as never having been there.
    //
    // This is the one place in the app that destroys real audio, and the
    // failure here was the quiet kind: unprefixed, fs::exists() answers
    // false for a file that is plainly present, so the entry was recorded
    // AlreadyAbsent and cleared from the manifest. The user was told the
    // track had been cleaned up, the track stayed on disk, and because the
    // manifest entry was gone nothing would ever retry it.
    {
        fs::remove(manifestPath);
        fs::path deep = root / "deep";
        std::error_code ec;
        for (char c = 'a'; c < 'f'; ++c) {
            deep = deep / std::string(40, c);
            fs::create_directories(seabass::infrastructure::longPathSafe(deep), ec);
        }
        fs::path filePath = deep / "long_orphan.mp3";
        assert(filePath.native().size() > 260);
        writeLongPathFile(filePath, "audio data");
        assert(fs::exists(seabass::infrastructure::longPathSafe(filePath)));

        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(filePath)));

        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(seabass::infrastructure::longPathSafe(filePath)));  // genuinely gone
        assert(manifest.list().empty());
        std::cout << "case 4 (track past MAX_PATH: really deleted, not reported already-absent) OK\n";
    }

    // A mixed batch: only the entries that actually get processed
    // (deleted or already-absent) are cleared -- an untouched entry
    // (e.g. one resolvePendingDeletions() would have excluded, deliberately
    // never passed in here) is left alone in the manifest.
    {
        fs::remove(manifestPath);
        fs::path deletableFile = root / "batch_deletable.mp3";
        touch(deletableFile);
        fs::path keepFile = root / "batch_still_referenced.mp3";
        touch(keepFile);

        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(deletableFile)));
        manifest.append(makeEntry(pathToUtf8(keepFile)));  // simulates an entry NOT passed to applyPendingDeletions

        std::vector<PendingDeletion> toDelete = {makeEntry(pathToUtf8(deletableFile))};
        auto outcomes = applyPendingDeletions(toDelete, pathToUtf8(root), manifest);
        everyEntryReportedOnce(toDelete, outcomes, false);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(deletableFile));
        assert(fs::exists(keepFile));  // untouched -- never in the deletion list

        auto remaining = manifest.list();
        assert(remaining.size() == 1);
        assert(remaining[0].filePath == pathToUtf8(keepFile));  // only the processed entry was cleared
        std::cout << "case 5 (mixed batch: only processed entries cleared, others left in the manifest) OK\n";
    }

    // Cancel between two files: the first is gone and cleared from the
    // manifest, the second is untouched on disk AND still listed, so a
    // later pass picks it up again.
    {
        fs::remove(manifestPath);
        fs::path first = root / "cancel_first.mp3";
        fs::path second = root / "cancel_second.mp3";
        touch(first);
        touch(second);

        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(first)));
        manifest.append(makeEntry(pathToUtf8(second)));

        seabass::application::CancellationToken cancel;
        size_t reported = 0;
        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest, cancel, [&](size_t done) {
            reported = done;
            cancel.cancel();  // the user pressed Cancel while the first file was being deleted
        });
        everyEntryReportedOnce(given, outcomes, true);

        assert(outcomes.size() == 1);
        assert(reported == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(first));
        assert(fs::exists(second));
        auto remaining = manifest.list();
        assert(remaining.size() == 1);
        assert(remaining[0].filePath == pathToUtf8(second));
        std::cout << "case 6 (cancel between files: the rest stays on disk and in the manifest) OK\n";
    }

    // An entry whose path is not under this stick's root is never
    // deleted, whatever the list says: a mount point that moved (a clone
    // with the same label took the original's place) makes the manifest
    // name a file on some other drive. It fails, and stays for review.
    {
        fs::remove(manifestPath);
        fs::path elsewhere = root.parent_path() / "seabass_pending_deletion_applier_test_other" / "victim.mp3";
        fs::create_directories(elsewhere.parent_path());
        touch(elsewhere);
        fs::path own = root / "own.mp3";
        touch(own);
        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(elsewhere)));
        manifest.append(makeEntry(pathToUtf8(own)));

        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);

        assert(outcomes.size() == 2);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Failed);
        assert(outcomes[0].failureReason.find("not on this stick") != std::string::npos);
        assert(fs::exists(elsewhere));
        assert(outcomes[1].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(own));
        auto remaining = manifest.list();
        assert(remaining.size() == 1 && remaining[0].filePath == pathToUtf8(elsewhere));
        fs::remove_all(elsewhere.parent_path());
        std::cout << "case: a path outside the stick root is refused and kept in the manifest OK\n";
    }

    // A path that reads as under the stick but runs through a link on the
    // way is not deleted (#179). A library whose Contents folder, or any
    // folder below it, is a link to the music folder on the computer names
    // the user's own files as if they were on the stick: the spelling check
    // above passes them, and deleting one deletes the original. It fails
    // with the reason said, stays in the manifest like any other refusal,
    // and the file behind the link keeps every byte. The same path through
    // a real folder is deleted as before.
    {
        fs::remove(manifestPath);
        const fs::path outside = root.parent_path() / "seabass_pending_deletion_applier_test_music";
        fs::create_directories(outside);
        std::ofstream(outside / "original.flac", std::ios::binary) << "the user's own recording";
        fs::create_directories(root / "Contents");
        const fs::path linked = root / "Contents" / "Linked";
        const std::string notLinked = seabass::testing::linkFolder(outside, linked);
        if (!notLinked.empty()) {
            std::cerr << notLinked << "\n";
        }
        assert(notLinked.empty() && "a check that cannot make its link has checked nothing");
        const fs::path throughLink = linked / "original.flac";
        assert(fs::exists(throughLink) && "the file is reachable by the spelling the manifest holds");

        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(throughLink)));
        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);

        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Failed);
        assert(outcomes[0].failureReason.find("link") != std::string::npos);
        assert(outcomes[0].failureReason.find("nothing deleted") != std::string::npos);
        assert(bytesOf(outside / "original.flac") == "the user's own recording");
        auto remaining = manifest.list();
        assert(remaining.size() == 1 && remaining[0].filePath == pathToUtf8(throughLink));

        // The same spelling through a folder of the stick's own.
        const std::string notUnlinked = seabass::testing::unlinkFolder(linked);
        assert(notUnlinked.empty());
        assert(bytesOf(outside / "original.flac") == "the user's own recording");
        touch(throughLink);
        outcomes = applyPendingDeletions(manifest.list(), pathToUtf8(root), manifest);
        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::Deleted);
        assert(!fs::exists(throughLink));
        assert(manifest.list().empty());
        assert(bytesOf(outside / "original.flac") == "the user's own recording");
        seabass::infrastructure::removeTreeBestEffort(outside);
        seabass::infrastructure::removeTreeBestEffort(root / "Contents");
        std::cout << "case: a file reached through a linked folder is refused, kept in the manifest, and its "
                     "original keeps its bytes OK\n";
    }

#if !defined(__APPLE__)
    // A list written on a Mac names the file with its accent stored as the
    // Mac lists it, the stick has it as one letter (#501). It may be another
    // song, and the list has nothing to tell by: the file stays, and the entry,
    // which names none, goes. With no such file it goes as any other.
    {
        fs::remove(manifestPath);
        const fs::path listed = root / "Contents" / pathFromUtf8("Bjo\xcc\x88rk") / pathFromUtf8("Cafe\xcc\x81.mp3");
        const fs::path stored = root / "Contents" / pathFromUtf8("Bj\xc3\xb6rk") / pathFromUtf8("Caf\xc3\xa9.mp3");
        touch(stored);
        PendingDeletionManifest manifest(pathToUtf8(manifestPath));
        manifest.append(makeEntry(pathToUtf8(listed)));
        const auto given = manifest.list();
        auto outcomes = applyPendingDeletions(given, pathToUtf8(root), manifest);
        everyEntryReportedOnce(given, outcomes, false);
        assert(outcomes.size() == 1);
        assert(outcomes[0].status == PendingDeletionOutcome::Status::OtherName);
        assert(outcomes[0].otherName == pathToUtf8(stored));
        assert(bytesOf(stored) == "audio data");
        assert(manifest.list().empty());

        fs::remove(stored);
        manifest.append(makeEntry(pathToUtf8(listed)));
        outcomes = applyPendingDeletions(manifest.list(), pathToUtf8(root), manifest);
        assert(outcomes.size() == 1 && outcomes[0].status == PendingDeletionOutcome::Status::AlreadyAbsent);
        assert(manifest.list().empty());
        seabass::infrastructure::removeTreeBestEffort(root / "Contents");
        std::cout << "case: a file with its accent stored another way is left and its entry goes OK\n";
    }
#endif

    // A file that is open, which Windows doesn't delete: Seabass's own
    // player is asked to let go of it, another program is waited for, and
    // one that keeps it is named. A stick pulled during the wait has no file
    // to remove, and nothing counts as deleted.
    {
        using Clock = std::chrono::steady_clock;
        enum class Ends { PlayerLetsGo, OtherLetsGo, Never, Pulled };
        for (const Ends ends : {Ends::PlayerLetsGo, Ends::OtherLetsGo, Ends::Never, Ends::Pulled}) {
            // The case before may have left its file listed.
            fs::remove(root / "held.tsv");
            PendingDeletionManifest manifest(pathToUtf8(root / "held.tsv"));
            const fs::path file = root / "Contents" / "held.mp3";
            const std::string name = pathToUtf8(file);
            touch(file);
            PendingDeletion entry;
            entry.filePath = name;
            manifest.append(entry);
            bool open = true;
            int asked = 0;
            const auto start = Clock::now();
            seabass::infrastructure::letGoOfFile() = [&](const std::string &path) {
                if (path == name && ++asked == 2 && ends == Ends::PlayerLetsGo) {
                    open = false;
                }
            };
            seabass::infrastructure::fileIsOpenForTesting() = [&](const std::string &path) {
                if (path == name && open && Clock::now() - start > std::chrono::milliseconds(200)) {
                    if (ends == Ends::Pulled) {
                        fs::remove(file);
                    }
                    open = ends == Ends::Never;
                }
                return path == name && open;
            };
            const auto outcomes = applyPendingDeletions(manifest.list(), pathToUtf8(root), manifest);
            seabass::infrastructure::letGoOfFile() = nullptr;
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            assert(outcomes.size() == 1 && asked > 0);
            using Status = PendingDeletionOutcome::Status;
            const Status wanted = ends == Ends::Never ? Status::Failed
                : ends == Ends::Pulled                ? Status::AlreadyAbsent
                                                      : Status::Deleted;
            if (outcomes[0].status != wanted) {
                std::cerr << "held file, case " << static_cast<int>(ends) << ": status " << static_cast<int>(outcomes[0].status)
                          << " " << outcomes[0].failureReason << "\n";
            }
            assert(outcomes[0].status == wanted);
            assert(fs::exists(file) == (ends == Ends::Never));
            assert(ends != Ends::Never || outcomes[0].failureReason == "another program has it open");
            assert(manifest.list().size() == (ends == Ends::Never ? 1u : 0u));
            fs::remove(file);
        }
        std::cout << "case: a file that is open is let go of or waited for, and named when it stays open OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
