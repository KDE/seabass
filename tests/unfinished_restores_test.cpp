// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// UnfinishedRestoreStore on its own, over a file of its own (#232): a
// record written, found by the stick's strong identity and by no other,
// replaced, stopped and removed; a file that cannot be read set aside
// under another name and answered as Unknown, never overwritten; and no
// record for a stick without a strong identity. And what the stick cards
// read: EditSessionRegistry answers for a stick by its mount point, and
// its revision moves with every write.

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>

#include <filesystem>
#include <iostream>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::UnfinishedRestore;
using seabass::gui::UnfinishedRestoreStore;
using Lookup = UnfinishedRestoreStore::Lookup;
namespace fs = std::filesystem;

namespace
{
int failures = 0;

void check(bool ok, const char *what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << '\n';
    if (!ok) {
        ++failures;
    }
}

UnfinishedRestore record(const QString &id, const QString &archive)
{
    UnfinishedRestore r;
    r.strongId = id;
    r.stickLabel = QStringLiteral("SHAKEDOWN8");
    r.archivePath = archive;
    r.archiveSize = 123456;
    r.archiveModifiedMs = 1766400000000;
    r.backupName = QStringLiteral("SHAKEDOWN8 before the gig");
    r.exact = true;
    r.startedUtc = QStringLiteral("2026-12-22T18:00:00Z");
    return r;
}
}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "unfinished-restores";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const QString path = QString::fromStdString(seabass::pathToGenericUtf8(scratch / "sub" / "unfinished-restores.json"));
    const UnfinishedRestoreStore store(path);

    check(store.find(QStringLiteral("hw:A")).lookup == Lookup::None, "nothing kept: None");
    check(store.find({}).lookup == Lookup::Unknown, "no strong identity: Unknown");
    check(!store.put(record({}, QStringLiteral("/b/x.zip"))), "no strong identity: no record");
    check(!QFile::exists(path), "and no file");

    const UnfinishedRestore a = record(QStringLiteral("hw:A"), QStringLiteral("/b/A.zip"));
    check(store.put(a), "a record is written, its directory made");
    auto found = store.find(QStringLiteral("hw:A"));
    check(found.lookup == Lookup::Found && found.restore == a, "and found whole");
    check(store.find(QStringLiteral("hw:B")).lookup == Lookup::None, "another stick: None");

    UnfinishedRestore b = record(QStringLiteral("hw:B"), QStringLiteral("/b/B.zip"));
    b.exact = false;
    check(store.put(b), "a second stick's record");
    UnfinishedRestore a2 = a;
    a2.archivePath = QStringLiteral("/b/A-2.zip");
    check(store.put(a2), "a new restore of the first stick");
    check(store.find(QStringLiteral("hw:A")).restore == a2, "replaces its record");
    check(store.find(QStringLiteral("hw:B")).restore == b, "and leaves the other");

    check(store.markStopped(QStringLiteral("hw:A"), QStringLiteral("2026-12-22T18:05:00Z")), "stopped");
    check(store.find(QStringLiteral("hw:A")).restore.stoppedUtc == QStringLiteral("2026-12-22T18:05:00Z"),
          "the stop time is kept");

    check(store.remove(QStringLiteral("hw:A")), "removed");
    check(store.find(QStringLiteral("hw:A")).lookup == Lookup::None, "gone");
    check(store.find(QStringLiteral("hw:B")).lookup == Lookup::Found, "the other stays");
    check(store.remove(QStringLiteral("hw:B")) && !QFile::exists(path), "the last one gone: no file");

    // A file that cannot be read may name a half-restored stick: set aside,
    // logged, and the lookup that met it says it does not know.
    {
        QFile damaged(path);
        damaged.open(QIODevice::WriteOnly);
        damaged.write("{\"restores\": [ {\"strongId\": \"hw:A\", \"archi");
    }
    check(store.find(QStringLiteral("hw:A")).lookup == Lookup::Unknown, "a damaged file: Unknown");
    const QString aside = store.setAsidePath();
    check(!aside.isEmpty() && QFile::exists(aside), "set aside under another name");
    {
        // In its place a new list that says where the damaged one went.
        QFile now(path);
        now.open(QIODevice::ReadOnly);
        const QByteArray bytes = now.readAll();
        check(!bytes.startsWith("{\"restores\": [ {\"strongId\""), "not left in place");
        check(bytes.contains(QFileInfo(aside).fileName().toUtf8()), "the new list names the set-aside file");
    }
    {
        QFile kept(aside);
        kept.open(QIODevice::ReadOnly);
        check(kept.readAll().startsWith("{\"restores\": [ {\"strongId\": \"hw:A\""), "kept as it was");
    }
    check(store.put(b) && store.find(QStringLiteral("hw:B")).lookup == Lookup::Found,
          "a new record after it goes into a new file");
    {
        QFile kept(aside);
        check(kept.exists() && kept.size() > 0, "the damaged one is not overwritten");
    }

    // A file of the wrong shape is no list either.
    {
        QFile wrong(path);
        wrong.open(QIODevice::WriteOnly | QIODevice::Truncate);
        wrong.write("[1, 2, 3]");
    }
    check(store.find(QStringLiteral("hw:B")).lookup == Lookup::Unknown, "a file of the wrong shape: Unknown");
    check(store.setAsidePath() != aside && QFile::exists(store.setAsidePath()), "set aside as well");

    // Once set aside, every reader, a new one too, does not know the
    // sticks the set-aside file may name (delta review SHOULD 3); a stick
    // written or removed since is known; with the set-aside file gone,
    // nothing is left that could name a stick.
    {
        const UnfinishedRestoreStore fresh(path);
        check(fresh.find(QStringLiteral("hw:A")).lookup == Lookup::Unknown, "set aside: a new reader is not told None");
        check(fresh.find(QStringLiteral("hw:B")).lookup == Lookup::Unknown,
              "set aside again: a stick written before it is not known either");
        check(fresh.put(b) && fresh.find(QStringLiteral("hw:B")).lookup == Lookup::Found, "written since: Found");
        check(fresh.remove(QStringLiteral("hw:B")) && fresh.find(QStringLiteral("hw:B")).lookup == Lookup::None,
              "removed since: None");
        check(QFile::exists(path), "the file stays while it names a set-aside one");
        check(UnfinishedRestoreStore(path).find(QStringLiteral("hw:A")).lookup == Lookup::Unknown,
              "still Unknown for the next reader");
        for (const QString &kept : QDir(QFileInfo(path).absolutePath())
                                       .entryList({QFileInfo(path).fileName() + QStringLiteral(".unreadable-*")})) {
            QFile::remove(QFileInfo(path).absolutePath() + QLatin1Char('/') + kept);
        }
        check(fresh.find(QStringLiteral("hw:A")).lookup == Lookup::None, "set-aside files gone: None");
        check(fresh.remove(QStringLiteral("hw:A")), "and it tidies up");
    }

    // A file that does not open may be whole: Unknown, and left where it is.
    {
        QFile::remove(path);
        QDir().mkpath(path + QStringLiteral("/in-the-way"));
        check(store.find(QStringLiteral("hw:A")).lookup == Lookup::Unknown, "does not open: Unknown");
        check(!store.put(b), "does not open: not written over");
        check(QFileInfo(path).isDir() && QFileInfo::exists(path + QStringLiteral("/in-the-way")), "left in place");
        QDir(path).removeRecursively();
    }

    // Another Seabass holding the list: a write waits, then gives up
    // rather than writing over it (SHOULD 4).
    {
        QLockFile other(path + QStringLiteral(".lock"));
        check(other.tryLock(0), "the other holds the lock");
        check(!store.put(b), "held: not written");
        other.unlock();
        check(store.put(b) && store.find(QStringLiteral("hw:B")).lookup == Lookup::Found, "let go: written");
        check(store.remove(QStringLiteral("hw:B")), "tidied");
    }

    // The stick cards' view, over the default file in the sandboxed home.
    {
        using seabass::gui::EditSessionRegistry;
        EditSessionRegistry *registry = EditSessionRegistry::instance();
        EditSessionRegistry::setStickIdentityProbeForTesting([](const QString &root) {
            return root == QStringLiteral("/media/HALF")
                ? EditSessionRegistry::ProbedIdentity{QStringLiteral("hw:HALF"), true}
                : EditSessionRegistry::ProbedIdentity{QStringLiteral("lib:weak"), false};
        });
        check(registry->unfinishedRestoreAt(QStringLiteral("/media/HALF")).isEmpty(), "registry: no record, empty");
        const int before = registry->unfinishedRestoresRevision();
        const UnfinishedRestoreStore home;
        check(home.put(record(QStringLiteral("hw:HALF"), QStringLiteral("/b/half.zip"))), "a record in the home");
        check(registry->unfinishedRestoresRevision() > before, "registry: the revision moves with a write");
        const QVariantMap found = registry->unfinishedRestoreAt(QStringLiteral("/media/HALF"));
        check(found.value(QStringLiteral("found")).toBool()
                  && found.value(QStringLiteral("backupName")).toString() == QStringLiteral("SHAKEDOWN8 before the gig"),
              "registry: found, with the backup's name");
        check(registry->unfinishedRestoreAt(QStringLiteral("/media/OTHER")).isEmpty(),
              "registry: a stick without a strong identity, empty");
        const int afterPut = registry->unfinishedRestoresRevision();
        check(home.remove(QStringLiteral("hw:HALF")), "removed from the home");
        check(registry->unfinishedRestoresRevision() > afterPut, "registry: and the revision moves again");
        check(registry->unfinishedRestoreAt(QStringLiteral("/media/HALF")).isEmpty(), "registry: gone");
        EditSessionRegistry::setStickIdentityProbeForTesting({});
    }

    fs::remove_all(scratch);
    if (failures) {
        std::cout << failures << " FAILED\n";
        return 1;
    }
    return 0;
}
