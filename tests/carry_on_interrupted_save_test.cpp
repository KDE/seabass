// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save cut off by a pulled stick, then Save pressed again (#232 S5).
//
// The pull stops the save in the middle of its writes, and the rollback
// cannot run either: the stick is gone. What was written stays written,
// the changes stay staged, and the save's backups and its note stay on the
// stick. Saving the staged changes on top of that half-write would apply
// them twice where they had already landed, and the three formats would
// disagree. So once the stick is back, Save first puts back what the
// interrupted save wrote, from its backups, checks the stick, and only
// then saves the changes again.
//
// Driven through the real session over a scratch stick. One change writes
// a line to three stand-ins, one per format; the pull is a write error
// (EIO) from the second stand-in on, for the change and for its rollback.
//
// - case 1: pulled, back, plain Save: each stand-in carries the line once.
// - case 2: back, but the restore fails too: nothing more is written, the
//   change stays staged and the interrupted save is still offered.
// - case 3: back, the restore runs, the check finds a damaged m.db: the
//   change is not saved again and stays staged; the stand-ins are as they
//   were before the first save.
// - case 4: a second Save while the first is running is not a second save.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <atomic>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

const std::string Before = "before\n";
const std::string Line = "the change\n";

// While set, every durable write fails as on a stick that is gone.
std::atomic<bool> pulled{false};

// Appends the line to each stand-in in turn; the pull comes after the
// first has landed.
class LineChange : public PendingChange
{
public:
    LineChange(std::vector<std::string> files, bool pullAfterFirst)
        : m_files(std::move(files)), m_pullAfterFirst(pullAfterFirst)
    {
    }
    QString id() const override { return QStringLiteral("test:line"); }
    QString description() const override { return QStringLiteral("write the line"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_files) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        bool first = true;
        for (const auto &file : m_files) {
            if (!first && m_pullAfterFirst) {
                // Once: saved again, the same change runs on a stick that is there.
                pulled = true;
                m_pullAfterFirst = false;
            }
            first = false;
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + Line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    std::vector<std::string> m_files;
    bool m_pullAfterFirst;
};

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path engine;
    std::vector<fs::path> standIns;

    explicit Stick(const fs::path &where) : root(where), pioneer(where / "PIONEER"), engine(where / "Engine Library")
    {
        fs::remove_all(root);
        standIns = {pioneer / "rekordbox" / "stand-in-pdb", pioneer / "rekordbox" / "stand-in-onelibrary",
                    engine / "Database2" / "stand-in-engine"};
        for (const auto &file : standIns) {
            write(file, Before);
        }
    }
    std::vector<std::string> files() const
    {
        std::vector<std::string> out;
        for (const auto &file : standIns) {
            out.push_back(pathToUtf8(file));
        }
        return out;
    }
    // How many times each stand-in carries the line.
    std::vector<int> lines() const
    {
        std::vector<int> out;
        for (const auto &file : standIns) {
            const std::string text = read(file);
            int count = 0;
            for (std::size_t at = text.find(Line); at != std::string::npos; at = text.find(Line, at + 1)) {
                ++count;
            }
            out.push_back(count);
        }
        return out;
    }
    bool asBefore() const
    {
        for (const auto &file : standIns) {
            if (read(file) != Before) {
                return false;
            }
        }
        return true;
    }
};

std::string said(const std::vector<int> &counts)
{
    std::string out;
    for (int count : counts) {
        out += std::to_string(count) + " ";
    }
    return out;
}

QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(60000)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

// The save pulled after its first write: it ends with an error, the
// rollback could not run, and the session holds the interrupted save.
bool pullMidSave(LibraryEditSession *session, const Stick &stick)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    pulled = false;
    if (!session->stage(std::make_unique<LineChange>(stick.files(), true))) {
        return false;
    }
    session->save();
    const QVariantMap summary = finishOne(finished);
    session->setStickPresent(false, QStringLiteral("hardware"));
    return !summary.value("error").toString().isEmpty() && session->interruptedSave() && session->pendingCount() == 1
           && stick.lines() == std::vector<int>{1, 0, 0};
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "carry_on_interrupted_save_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-S5"), true}; });
    infrastructure::setDurableStepFailureForTests(
        [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks"));
    const auto open = [&](const QString &id, const Stick &stick) {
        return registry.openSession(id, QStringLiteral("S5"), pathToQString(stick.pioneer), pathToQString(stick.engine));
    };

    // ---- 1. pulled, back, plain Save: the three agree ------------------------------------------------------
    {
        Stick stick(scratch / "one");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-one"), stick);
        check(pullMidSave(session, stick), "case 1: the pull leaves an interrupted save (lines " + said(stick.lines()) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(),
              "case 1: the save after the return ends well: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1},
              "case 1: each stand-in carries the line once, not twice (lines " + said(stick.lines()) + ")");
        check(!session->interruptedSave() && session->pendingCount() == 0, "case 1: nothing interrupted, nothing staged");
        check(session->canUndo(), "case 1: and the save can be undone");
        std::cout << "case 1 (pulled mid-save, back, plain Save: the three formats agree) done\n";
    }

    // ---- 2. the restore fails too: nothing more is written ---------------------------------------------
    {
        Stick stick(scratch / "two");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-two"), stick);
        check(pullMidSave(session, stick), "case 2: the pull leaves an interrupted save");
        session->setStickPresent(true, QStringLiteral("hardware"));
        pulled = true;  // still nothing can be written
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const QVariantMap summary = finishOne(finished);
        pulled = false;
        check(!summary.value("error").toString().isEmpty(), "case 2: the save says it could not finish");
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 2: nothing more is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 2: the change stays staged");
        check(session->interruptedSave() && session->canUndo(), "case 2: and the interrupted save is still offered");
        std::cout << "case 2 (the restore fails: nothing more is written, the change stays staged) done\n";
    }

    // ---- 3. the check finds a damaged m.db: the change is not saved again ------------------------------
    {
        Stick stick(scratch / "three");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-three"), stick);
        check(pullMidSave(session, stick), "case 3: the pull leaves an interrupted save");
        pulled = false;
        // What a player, or the pull itself, could have left behind.
        write(stick.engine / "Database2" / "m.db", "not a database at all, only some bytes standing where it was");
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const QVariantMap summary = finishOne(finished);
        const std::string error = summary.value("error").toString().toStdString();
        check(error.find("m.db") != std::string::npos, "case 3: the save says what it found: " + error);
        check(stick.asBefore(), "case 3: what the interrupted save wrote is put back, nothing new (lines "
                                    + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 3: the change stays staged");
        std::cout << "case 3 (the check finds a problem: the change is not saved again) done\n";
    }

    // ---- 4. a second Save while the first runs is not a second save ------------------------------------
    {
        Stick stick(scratch / "four");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-four"), stick);
        check(pullMidSave(session, stick), "case 4: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(), "case 4: the save ends well");
        check(!finished.wait(2000), "case 4: one save, one summary");
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 4: the line once in each (lines " + said(stick.lines()) + ")");
        std::cout << "case 4 (a second Save while the first runs) done\n";
    }

    infrastructure::setDurableStepFailureForTests(nullptr);
    if (failures > 0) {
        std::cerr << "carry_on_interrupted_save_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "carry_on_interrupted_save_test: all passed\n";
    return 0;
}
