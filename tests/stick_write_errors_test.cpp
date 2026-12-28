// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Errors the device gives while a save writes (#364): each place that can
// meet one counts it, and it is held against the stick only after a save
// that failed, with the very same device still there.

#include <QCoreApplication>
#include <QSignalSpy>

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/local/stick_trouble_history.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using infrastructure::DeviceWriteErrorWatch;
using infrastructure::DurableStep;
using infrastructure::media::MountedDevice;
using Event = domain::StickTroubleNote::Event;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        ++failures;
    }
}

// Writes a file on the stick, and fails with it or not.
class WriteOne : public gui::PendingChange
{
public:
    // No file: applied, and nothing written.
    WriteOne(std::string file, bool fails) : m_file(std::move(file)), m_fails(fails) {}
    QString id() const override { return QStringLiteral("probe:1"); }
    QString description() const override { return QStringLiteral("probe"); }
    QString unit() const override { return QStringLiteral("probes"); }
    QStringList formatsTouched() const override { return {}; }
    gui::ChangeOutcome apply(gui::SaveContext &) override
    {
        if (!m_file.empty()) {
            // The first lands whatever the test makes of the second.
            infrastructure::writeFileDurablyAtomic(m_file.substr(0, m_file.rfind('/')) + "/lands.bin", "x");
            infrastructure::writeFileDurablyAtomic(m_file, "x");
        }
        return m_fails ? gui::ChangeOutcome::failure(QStringLiteral("it failed")) : gui::ChangeOutcome::success();
    }

private:
    std::string m_file;
    bool m_fails;
};

// Replaces a file that the save backs up first.
class Replace : public gui::PendingChange
{
public:
    Replace(std::string id, std::string file, std::string bytes) : m_id(std::move(id)), m_file(std::move(file)), m_bytes(std::move(bytes)) {}
    QString id() const override { return QString::fromStdString(m_id); }
    QString description() const override { return id(); }
    QString unit() const override { return QStringLiteral("probes"); }
    QStringList formatsTouched() const override
    {
        return playlistEdit ? QStringList{QStringLiteral("rekordbox")} : QStringList();
    }
    bool savesWithoutUndoCopy() const override { return withoutUndoCopy; }
    QString playlistEdited() const override { return playlistEdit ? QStringLiteral("a playlist") : QString(); }
    std::vector<gui::BackupTarget> filesToBackup(gui::SaveContext &) const override
    {
        gui::BackupTarget target;
        target.file = m_file;
        target.label = "probe";
        return {target};
    }
    gui::ChangeOutcome apply(gui::SaveContext &ctx) override
    {
        applied += m_id;
        if (instead) {
            instead(ctx);
            return gui::ChangeOutcome::success();
        }
        return infrastructure::writeFileDurablyAtomic(m_file, m_bytes)
            ? gui::ChangeOutcome::success()
            : gui::ChangeOutcome::failure(QStringLiteral("it failed"));
    }
    static inline std::string applied;
    // Runs in place of the write.
    std::function<void(gui::SaveContext &)> instead;
    // Its undo copy is made while it is applied.
    bool playlistEdit = false;
    // May go on with no backup.
    static inline bool withoutUndoCopy = false;

private:
    std::string m_id;
    std::string m_file;
    std::string m_bytes;
};

std::string contentOf(const std::string &file)
{
    std::ifstream in(pathFromUtf8(file), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::testing::everyScratchFolderIsAStick();
    tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path dir = testing::scratchRoot() / "seabass_stick_write_errors_test";
    fs::remove_all(dir);
    fs::create_directories(dir / "STICK" / "Engine Library");
    fs::create_directories(dir / "STICK2");
    testing::freshSeabassHome();
    testing::sandboxSeabassHome(dir / "home");
    testing::sandboxSettings(dir / "config");
    QCoreApplication app(argc, argv);
    const std::string stick = pathToUtf8(dir / "STICK");
    const std::string other = pathToUtf8(dir / "STICK2");
    const std::string file = stick + "/a.bin";

#if !defined(_WIN32)
    const auto failAt = [](DurableStep wanted, int why) {
        infrastructure::setDurableStepFailureForTests(
            [wanted, why](const std::string &, DurableStep step) { return step == wanted ? why : 0; });
    };
    const auto counted = [&](const std::string &folder, auto &&work) {
        const DeviceWriteErrorWatch watch(folder);
        work();
        return watch.count();
    };
    const auto writes = [&]() { infrastructure::writeFileDurablyAtomic(file, "x"); };
    const auto appends = [&]() { infrastructure::appendToFileDurably(file, "x"); };
    const auto batch = [&]() {
        infrastructure::DeferredDurableWrites later;
        std::string error;
        if (later.write(file, "x")) {
            check(!later.commit(error), "the batch says that it failed");
        }
    };

    for (const DurableStep step : {DurableStep::Write, DurableStep::Flush}) {
        const std::string at = step == DurableStep::Write ? "a write" : "a flush";
        failAt(step, EIO);
        check(counted(stick, writes) == 1, at + " that fails is counted");
        check(counted(stick + "/", appends) == 1, at + " of a file added to");
        check(counted(stick, batch) == 1, at + " of a batch");
        check(counted(other, writes) == 0 && counted(pathToUtf8(dir / "STI"), writes) == 0, at + " elsewhere is not");
        failAt(step, ENOSPC);
        check(counted(stick, writes) == 0, at + " on a full stick is not");
        failAt(step, EACCES);
        check(counted(stick, writes) == 0, at + " without the permission is not");
    }
    infrastructure::setDurableStepFailureForTests({});
    infrastructure::setFilesystemFlushForTests([](const std::string &, std::error_code &error) {
        error = std::make_error_code(std::errc::io_error);
        return infrastructure::FilesystemFlush::Failed;
    });
    check(counted(stick, batch) == 1, "a file system that cannot be flushed is counted");
    infrastructure::setFilesystemFlushForTests({});
    infrastructure::setDirectorySyncFailureForTests(
        [](const std::string &) { return std::make_error_code(std::errc::io_error); });
    check(counted(stick, writes) == 1, "a folder that cannot be flushed is counted");
    infrastructure::setDirectorySyncFailureForTests({});
    check(counted(stick, writes) == 0, "a write that works is not");
    const auto goodBatch = [&]() {
        infrastructure::DeferredDurableWrites later;
        std::string error;
        check(later.write(file, "x") && later.commit(error), "the batch lands");
    };
    const auto landed = [&](const std::string &folder, auto &&work) {
        const DeviceWriteErrorWatch watch(folder);
        work();
        return watch.landed();
    };
    check(landed(stick, writes) == 1 && landed(stick, appends) == 1 && landed(stick, goodBatch) == 1,
          "each write that works is counted as landed");
    check(landed(other, writes) == 0 && landed(stick, [] {}) == 0, "one elsewhere, or none, is not");
    failAt(DurableStep::Write, ENOSPC);
    check(landed(stick, writes) == 0 && landed(stick, appends) == 0, "nor one that fails");
    infrastructure::setDurableStepFailureForTests({});
    // Its last step: every file has its name by then.
    infrastructure::setDirectorySyncFailureForTests(
        [](const std::string &) { return std::make_error_code(std::errc::io_error); });
    check(landed(stick, batch) == 0, "nor the files of a batch that fails at its end");
    infrastructure::setDirectorySyncFailureForTests({});

    // Saves of a session. What the stick is, before and after, is faked.
    const gui::StickWriteKey key{"test-stick-write-errors", {}};
    gui::setStickWriteKeyLookupForTesting([&](const std::string &) { return std::optional(key); });
    const MountedDevice usual{"sdz1", "41", "1000", "vfat", false, false};
    std::optional<MountedDevice> before = usual;
    std::optional<MountedDevice> after = usual;
    bool asked = false;
    gui::setMountedDeviceForTesting([&](const std::string &) { return std::exchange(asked, true) ? after : before; });
    gui::EditSessionRegistry registry(
        std::make_unique<infrastructure::local::FileLibraryEditLockStore>(dir / "locks"));
    gui::LibraryEditSession *session = registry.openSession(QStringLiteral("lib"), QStringLiteral("S"));
    session->setLibraryPaths(QString(), QString::fromStdString(stick + "/Engine Library"));
    bool writesAFile = true;
    const auto save = [&](int why, bool fails) {
        infrastructure::setDurableStepFailureForTests([why, file](const std::string &path, DurableStep step) {
            return step == DurableStep::Write && path.rfind(file, 0) == 0 ? why : 0;
        });
        asked = false;
        QSignalSpy finished(session, &gui::LibraryEditSession::saveFinished);
        check(session->stage(std::make_unique<WriteOne>(writesAFile ? file : std::string(), fails)), "staged");
        session->save();
        check(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }), "the save ended");
        infrastructure::setDurableStepFailureForTests({});
        session->discard();
        return session->lastSummary().value(QStringLiteral("error")).toString().toStdString();
    };
    const auto notes = [&]() { return infrastructure::local::StickTroubleHistory().forStick(key.stickIdentifier); };
    const auto says = [](const std::string &error, const char *text) { return error.find(text) != std::string::npos; };
    const auto saysNothing = [&](const std::string &error) {
        return !error.empty() && !says(error, gui::StickGaveAWriteError) && !says(error, gui::StickGaveWriteErrors);
    };

    check(saysNothing(save(ENOSPC, true)) && notes().empty(), "a full stick");
    check(save(EIO, false).empty() && notes().empty(), "an error in a save that landed all the same");
    after = std::nullopt;
    check(saysNothing(save(EIO, true)) && notes().empty(), "a stick that was pulled");
    after = usual;
    after->diskSequence = "42";
    check(saysNothing(save(EIO, true)) && notes().empty(), "pulled, and back before anybody looked");
    after = usual;
    after->mountedReadOnly = true;
    check(saysNothing(save(EIO, true)) && notes().empty(), "a damaged FAT, turned read-only");
    before->filesystem = "ntfs3";
    after = before;
    check(saysNothing(save(EIO, true)) && notes().empty(), "a file system that stays writable when it is damaged");
    before = std::nullopt;
    after = std::nullopt;
    check(saysNothing(save(EIO, true)) && notes().empty(), "a system that cannot tell");
    before = usual;
    after = usual;

    check(save(0, false).empty() && notes().empty(), "a clean save leaves no note on a stick without trouble");
    const std::string first = save(EIO, true);
    check(says(first, gui::StickGaveAWriteError) && says(first, "it failed") && notes().size() == 1,
          "the first error: what to try, beside why the save failed: " + first);
    const auto trouble = [&]() {
        return domain::stickTroubleFor({}, notes(), notes().back().atUnix);
    };
    check(trouble() == domain::StickTrouble::None, "and nothing is held against the stick");
    // Another day's.
    infrastructure::local::StickTroubleHistory().append(key.stickIdentifier,
                                                        {notes().front().atUnix - 2 * 24 * 3600, Event::WriteError});
    check(says(save(EIO, true), gui::StickGaveWriteErrors) && trouble() == domain::StickTrouble::ProbablyWornOut,
          "an error again: probably worn out");
    const auto cleanSaves = [&]() {
        int n = 0;
        for (const domain::StickTroubleNote &note : notes()) {
            n += note.event == Event::CleanSave ? 1 : 0;
        }
        return n;
    };
    writesAFile = false;
    check(save(0, false).empty() && cleanSaves() == 0, "a save that wrote nothing to the stick says nothing of it");
    writesAFile = true;
    check(save(EIO, false).empty() && cleanSaves() == 0, "nor does one that landed with an error");
    const std::int64_t start = notes().back().atUnix;
    for (int i = 0; i < domain::CleanSavesThatClear; ++i) {
        gui::setStickTroubleClockForTesting([&, i] { return start + (i + 1) * domain::CleanSaveEverySeconds; });
        check(trouble() == domain::StickTrouble::ProbablyWornOut, "not let go after " + std::to_string(i));
        check(save(0, false).empty() && save(0, false).empty() && cleanSaves() == i + 1, "two clean saves of a day");
    }
    check(trouble() == domain::StickTrouble::None, "clean saves on three days, and it is let go");
    gui::setStickTroubleClockForTesting([&] { return start + 9 * domain::CleanSaveEverySeconds; });
    check(save(0, false).empty() && cleanSaves() == domain::CleanSavesThatClear, "and nothing more is noted");
    gui::setStickTroubleClockForTesting({});

    // #407: a full restore reads even the files that look unchanged when the
    // stick gave read errors lately, and only then.
    check(!gui::readErrorsNoted(std::nullopt), "no stick, no read errors");
    check(!gui::readErrorsNoted(key), "write errors and clean saves are no read errors");
    const gui::StickWriteKey readStick{"test-stick-read-errors", {}};
    const std::int64_t now = notes().back().atUnix;
    gui::setStickTroubleClockForTesting([&] { return now; });
    infrastructure::local::StickTroubleHistory().append(readStick.stickIdentifier,
                                                        {now - domain::NotesCountSeconds - 60, Event::ReadError});
    check(!gui::readErrorsNoted(readStick), "a read error too long ago");
    infrastructure::local::StickTroubleHistory().append(readStick.stickIdentifier, {now - 3600, Event::ReadError});
    check(gui::readErrorsNoted(readStick), "a read error lately");
    check(!gui::readErrorsNoted(key), "on that stick, not this one");
    gui::setStickTroubleClockForTesting({});

    // A flush the stick does not take after a rename (#542): the save stops
    // before the next file and goes back.
    {
        const std::string one = stick + "/one.bin";
        const std::string two = stick + "/Engine Library/two.bin";
        const std::string *failing = nullptr;  // the content whose folder flush fails
        const std::string *failingIn = nullptr;
        std::string failFolder;  // or every flush of the folders under this one
        std::errc lostTo = std::errc::io_error;
        int rewritten = 0;       // folder flushes after the failure with the old content in place
        bool failed = false;
        const auto watch = [&](const std::string &folder) -> std::error_code {
            const bool now = !failFolder.empty()
                ? folder.rfind(failFolder, 0) == 0
                : failing != nullptr && pathFromUtf8(folder) == pathFromUtf8(*failingIn).parent_path()
                    && contentOf(*failingIn) == *failing && !failed;
            if (now) {
                failed = true;
                return std::make_error_code(lostTo);
            }
            rewritten += failed && folder == stick && contentOf(one) == "old one" ? 1 : 0;
            return {};
        };
        std::function<void(gui::SaveContext &)> instead;
        bool playlistEdit = false;
        const auto run = [&](const std::string &bytes) {
            infrastructure::writeFileDurablyAtomic(one, "old one");
            infrastructure::writeFileDurablyAtomic(two, "old two");
            Replace::applied.clear();
            failed = false;
            rewritten = 0;
            infrastructure::setDirectorySyncFailureForTests(watch);
            QSignalSpy finished(session, &gui::LibraryEditSession::saveFinished);
            auto first = std::make_unique<Replace>("replace:1", one, bytes);
            first->instead = instead;
            first->playlistEdit = playlistEdit;
            check(session->stage(std::move(first))
                      && (playlistEdit || session->stage(std::make_unique<Replace>("replace:2", two, "new two"))),
                  "both staged");
            session->save();
            check(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }), "the save ended");
            infrastructure::setDirectorySyncFailureForTests({});
            session->discard();
            return session->lastSummary();
        };
        const auto text = [](const QVariantMap &summary, const char *key) {
            return summary.value(QLatin1String(key)).toString().toStdString();
        };
        const char *const notTaken = gui::StickDidNotTakeIt::NotTaken;
        const std::string newOne = "new one";
        const std::string backups = infrastructure::backup::backupDirForStickRoot(stick);
        const auto records = [&] { return infrastructure::backup::FilesystemBackupStore(backups).list().size(); };
        const auto noted = [&] { return infrastructure::backup::interruptedSaveRecords(backups).size(); };
        fs::remove_all(pathFromUtf8(backups));
        failing = &newOne;
        failingIn = &one;
        const std::string stopped = text(run(newOne), "error");
        check(says(stopped, notTaken) && !says(stopped, "Nothing was changed") && Replace::applied == "replace:1",
              "a lost flush stops the save before the next change: " + stopped + " " + Replace::applied);
        check(contentOf(one) == "old one" && contentOf(two) == "old two", "and what it wrote goes back");
        check(records() == 1 && noted() == 1 && says(stopped, "restores this save's backup"),
              "its backup stays, and the note of it: " + std::to_string(records()) + " " + std::to_string(noted()));
        // Reads as it was, from memory: written again all the same.
        const std::string same = "old one";
        failing = &same;
        check(says(text(run(same), "error"), notTaken) && rewritten > 0,
              "a file that reads as it was is put back too, " + std::to_string(rewritten));
        // The last change's, with nothing after it that would stop.
        const std::string newTwo = "new two";
        failing = &newTwo;
        failingIn = &two;
        const std::string atLast = text(run(newOne), "error");
        check(says(atLast, notTaken) && Replace::applied == "replace:1replace:2"
                  && contentOf(one) == "old one" && contentOf(two) == "old two",
              "a lost flush of the last change takes the save back: " + atLast + " " + Replace::applied);
        failing = &newOne;
        failingIn = &one;
        // The backup and its note, before the first file.
        failFolder = stick + "/Seabass/backups";
        const auto recordsBefore = records();
        const std::string early = text(run(newOne), "error");
        check(records() == recordsBefore, "nothing written, no backup left");
        check(failed && says(early, notTaken) && says(early, "Nothing was changed") && Replace::applied.empty()
                  && contentOf(one) == "old one",
              "a lost flush of the backup stops the save before the first file: " + early + " " + Replace::applied);
        // The same of a backup made while the change is applied: before the
        // first file, which waits for it.
        bool wentOn = false;
        playlistEdit = true;
        instead = [&](gui::SaveContext &ctx) {
            ctx.joinUndoCopy();
            wentOn = true;
        };
        const auto notedBefore = noted();
        const std::string alongside = text(run(newOne), "error");
        check(records() == recordsBefore && noted() == notedBefore,
              "nothing written, so no backup left and no note of it: " + std::to_string(records()));
        check(failed && says(alongside, notTaken) && says(alongside, "Nothing was changed") && !wentOn,
              "a lost flush of a backup made meanwhile: " + alongside);
        playlistEdit = false;
        failFolder.clear();
        // In the middle of a change: before it writes the next file.
        instead = [&](gui::SaveContext &ctx) {
            infrastructure::writeFileDurablyAtomic(one, newOne);
            ctx.backupOnce(two, "probe");
            wentOn = true;
        };
        const std::string within = text(run(newOne), "error");
        check(failed && says(within, notTaken) && !wentOn && contentOf(one) == "old one",
              "a lost flush stops a change before its next file: " + within);
        // At the end, where a save writes its libraries.
        instead = [&](gui::SaveContext &ctx) {
            ctx.onFinish([&](bool ok) {
                if (ok) {
                    infrastructure::writeFileDurablyAtomic(one, newOne);
                }
            });
        };
        const std::string atEnd = text(run(newOne), "error");
        check(failed && says(atEnd, notTaken) && contentOf(one) == "old one" && contentOf(two) == "old two",
              "a lost flush at the end of a save takes it back: " + atEnd);
        check(atEnd.find(notTaken) == atEnd.rfind(notTaken), "and is said once: " + atEnd);
        instead = {};
        // Full, not failing.
        lostTo = std::errc::no_space_on_device;
        const std::string full = text(run(newOne), "error");
        check(says(full, notTaken) && says(full, "because it is full") && !says(full, "failing"), "a full stick: " + full);
        lostTo = std::errc::io_error;
        // A save that went on with no backup promises none.
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
            return path.rfind(backups, 0) == 0 ? ENOSPC : 0;
        });
        Replace::withoutUndoCopy = true;
        const std::string without = text(run(newOne), "error");
        Replace::withoutUndoCopy = false;
        infrastructure::setDurableStepFailureForTests({});
        check(says(without, notTaken) && says(without, "then save again") && !says(without, "backup")
                  && !says(without, "Undo Last Save") && contentOf(one) == "old one",
              "a save without a backup: " + without);
        // Another stick's, or this computer's.
        failFolder.clear();
        failing = nullptr;
        {
            infrastructure::setDirectorySyncFailureForTests(
                [](const std::string &) { return std::make_error_code(std::errc::io_error); });
            infrastructure::writeFileDurablyAtomic(other + "/elsewhere.bin", "x");
        }
        failFolder = other;
        instead = [&](gui::SaveContext &) {
            infrastructure::writeFileDurablyAtomic(one, newOne);
            infrastructure::writeFileDurablyAtomic(other + "/elsewhere.bin", "y");
        };
        const QVariantMap good = run(newOne);
        instead = {};
        check(failed && text(good, "error").empty() && text(good, "warning").empty() && contentOf(one) == newOne
                  && contentOf(two) == "new two",
              "one that failed elsewhere stops nothing: " + text(good, "error") + text(good, "warning"));
        // The last flush of all.
        failFolder.clear();
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &error) {
            if (path == stick && contentOf(two) == "new two") {
                error = std::make_error_code(std::errc::io_error);
                return infrastructure::FilesystemFlush::Failed;
            }
            return infrastructure::FilesystemFlush::Done;
        });
        // Short of room, where a save lets old backups go.
        infrastructure::backup::StickSpace tight;
        tight.capacityBytes = 32'000'000'000;
        tight.freeBytes = tight.headroomBytes() - 1;
        gui::SaveContext::setDefaultMeasuredSpaceForTesting(tight);
        const auto oldRecords = records();
        const QVariantMap last = run(newOne);
        infrastructure::setFilesystemFlushForTests({});
        check(records() == oldRecords + 1, "and no backup goes: " + std::to_string(oldRecords) + " to " + std::to_string(records()));
        check(text(run(newOne), "error").empty() && records() < oldRecords + 2,
              "as they do otherwise: " + std::to_string(records()));
        gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        check(text(last, "error").empty() && says(text(last, "warning"), notTaken) && contentOf(one) == newOne,
              "the last flush that fails is said, and the save stays: " + text(last, "error") + text(last, "warning"));
    }

    gui::setMountedDeviceForTesting({});
    gui::setStickWriteKeyLookupForTesting({});
#endif

    fs::remove_all(dir);
    std::cout << (failures ? "stick_write_errors_test: FAILED\n" : "stick_write_errors_test: OK\n");
    std::cout.flush();
    return failures ? 1 : 0;
}
