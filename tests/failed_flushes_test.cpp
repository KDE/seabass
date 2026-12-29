// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// FailedFlushStore (#532): a note stands until its stick is seen gone, over
// a restart of Seabass too; a failure after that is told as the second; and
// a note that cannot be written holds for this run. And what a stick's card
// asks: EditSessionRegistry answers by the mount point.

#include <QCoreApplication>
#include <QFile>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/failed_flushes.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::FailedFlushStore;
namespace fs = std::filesystem;

namespace
{
int failures = 0;

void check(bool ok, const char *what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failures += ok ? 0 : 1;
}

enum class Is { Unknown, Standing, StandingAgain, Unplugged };

Is state(const FailedFlushStore &store, const QString &key)
{
    const auto flush = store.find(key);
    return !flush ? Is::Unknown : flush->unplugged ? Is::Unplugged : flush->again ? Is::StandingAgain : Is::Standing;
}
}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QCoreApplication app(argc, argv);
    const fs::path scratch = seabass::testing::scratchRoot() / "failed-flushes";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    const QString path = QString::fromStdString(seabass::pathToGenericUtf8(scratch / "sub" / "failed-flushes.json"));
    const FailedFlushStore store(path);
    const QString a = QStringLiteral("hw:A");
    const QString placeA = QStringLiteral("/media/A");
    const QString placeB = QStringLiteral("/media/B");
    const QString nameless = FailedFlushStore::keyFor({}, placeB);
    check(FailedFlushStore::keyFor(a, placeA) == a && nameless != placeB, "the key is the stick's identity, else its place");

    store.stickGone(placeA);
    store.remove(a);
    check(state(store, a) == Is::Unknown && !QFile::exists(path), "nothing noted: nothing written");

    store.noteFailed(a, placeA);
    store.noteFailed(a, placeA);
    check(state(store, a) == Is::Standing, "a failed flush, and the next one of the same restore");
    check(state(FailedFlushStore(path), a) == Is::Standing, "Seabass started again: it stands");
    store.stickGone(placeB);
    check(state(store, a) == Is::Standing, "another stick gone: it stands");
    store.stickGone(placeA);
    check(state(store, a) == Is::Unplugged, "the stick gone");
    store.noteFailed(a, placeB);
    check(state(store, a) == Is::StandingAgain, "failed again after that");
    store.stickGone(placeB);
    store.noteFailed(a, placeA);
    check(state(store, a) == Is::StandingAgain, "and again");

    // As Seabass starts.
    store.noteFailed(nameless, placeB);
    store.sticksAtStart({{placeA, a}, {placeB, nameless}});
    check(state(store, a) == Is::StandingAgain && state(store, nameless) == Is::Standing, "both still there: both stand");
    store.sticksAtStart({{placeA, QStringLiteral("hw:C")}, {placeB, nameless}});
    check(state(store, a) == Is::Unplugged && state(store, nameless) == Is::Standing, "another stick at the place of one");
    store.stickGone(placeB);
    check(state(store, nameless) == Is::Unplugged && store.find(nameless)->onlyPulled && store.find(nameless)->onlyThePlace
              && !store.find(a)->onlyThePlace,
          "a stick without an identity: whatever is there next is compared, and not said to have failed before");
    store.noteFailed(nameless, placeB);
    check(state(store, nameless) == Is::Standing, "a flush that fails there then is the first");
    store.stickGone(placeB);
    store.noteSound(nameless, QStringLiteral("/backups/any.zip"));
    check(state(store, nameless) == Is::Unknown, "compared once, whatever the backup: the next stick there is not");
    store.remove(a);
    check(state(store, a) == Is::Unknown, "removed");

    // Pulled while a restore or a copy wrote (#604): as unplugged after a
    // failed flush, but no failure of its own.
    const auto onlyPulled = [&store](const QString &key) { const auto flush = store.find(key); return flush && flush->onlyPulled; };
    store.notePulled(a, placeA);
    store.stickGone(placeA);
    store.notePulled(a, placeA);
    check(state(store, a) == Is::Unplugged && onlyPulled(a), "pulled, twice");
    check(FailedFlushStore(path).find(a)->onlyPulled, "Seabass started again: it is known");
    store.noteFailed(a, placeA);
    check(state(store, a) == Is::Standing && !onlyPulled(a), "a flush that fails after that is the first");
    store.notePulled(a, placeA);
    check(state(store, a) == Is::Unplugged && !onlyPulled(a), "pulled after a failed flush: that one is remembered");
    store.noteFailed(a, placeA);
    check(state(store, a) == Is::StandingAgain, "and the next one is the second");
    store.sticksAtStart({{placeA, FailedFlushStore::keyFor({}, placeA)}});
    check(state(store, a) == Is::StandingAgain, "at the start, a stick there whose identity cannot be read: it stands");
    store.sticksAtStart({});
    check(state(store, a) == Is::Unplugged, "nothing there: unplugged");
    store.remove(a);
    store.notePulled(nameless, placeB);
    store.stickGone(placeB);
    check(state(store, nameless) == Is::Unplugged, "a stick without an identity, pulled: what is there next is compared");
    store.remove(nameless);

    // Noted before the first write, for a run that is never heard of again,
    // and which backup it was of.
    const QString x = QStringLiteral("/backups/X.zip");
    const QString y = QStringLiteral("/backups/Y.zip");
    const QString z = QStringLiteral("/backups/Z.zip");
    store.noteWriting(a, placeA, x);
    check(FailedFlushStore(path).find(a, x)->onlyPulled && state(store, a) == Is::Unplugged, "writing: as pulled, from the start");
    store.noteSound(a, x);
    check(state(store, a) == Is::Unknown, "all of it there: no note");
    store.noteWriting(a, placeA, x);
    check(store.find(a, y).has_value(), "X cut short: Y may share its songs");
    store.noteWriting(a, placeA, y);
    store.noteSound(a, y);
    check(!store.find(a, y) && FailedFlushStore(path).find(a, x) && store.find(a, z), "Y whole: only X and others are in doubt");
    store.noteWriting(a, placeA, z);
    check(store.find(a, y).has_value(), "Z writes over it: Y is in doubt until Z is there");
    store.noteSound(a, z);
    store.noteSound(a, x);
    check(state(store, a) == Is::Unknown, "X whole too: no note");
    const fs::path updated = scratch / "Y.zip";
    std::ofstream(updated) << "a backup";
    const QString real = QString::fromStdString(seabass::pathToGenericUtf8(updated));
    store.noteWriting(a, placeA, x);
    store.noteSound(a, real);
    check(!store.find(a, real), "a backup put there whole");
    fs::last_write_time(updated, fs::last_write_time(updated) + std::chrono::hours(1));
    check(store.find(a, real).has_value(), "updated since: it can hold songs of X that it did not");
    store.remove(a);
    store.noteFailed(a, placeA, x);
    store.noteWriting(a, placeA, x);
    check(state(store, a) == Is::Standing, "writing again after a failed flush: that note stands");
    store.remove(a);

    // A folder in the way: the file can be neither read nor written.
    QFile::remove(path);
    fs::create_directories(scratch / "sub" / "failed-flushes.json" / "in the way");
    store.noteFailed(a, placeA);
    check(state(FailedFlushStore(path), a) == Is::Standing, "cannot be written: this run knows it all the same");
    store.stickGone(placeA);
    check(state(store, a) == Is::Unplugged, "and that the stick went");
    store.remove(a);
    check(state(store, a) == Is::Unknown, "and that it is over");

    // What the stick's card asks.
    EditSessionRegistry *registry = EditSessionRegistry::instance();
    EditSessionRegistry::setStickIdentityProbeForTesting([&](const QString &root) {
        return root == placeA ? EditSessionRegistry::ProbedIdentity{a, true} : EditSessionRegistry::ProbedIdentity{};
    });
    const auto said = [&](const QString &place, const char *what) {
        return registry->unfinishedRestoreAt(place).value(QLatin1String(what)).toBool();
    };
    const int before = registry->unfinishedRestoresRevision();
    FailedFlushStore().noteFailed(a, placeA);
    FailedFlushStore().noteFailed(nameless, placeB);
    check(registry->unfinishedRestoresRevision() > before, "a card reads it again");
    check(said(placeA, "notAllTaken") && !said(placeA, "notAllTakenAgain") && said(placeB, "notAllTaken"), "told by the place");
    seabass::gui::StickEvents::instance().announceStickGone(placeA);
    check(!said(placeA, "notAllTaken") && said(placeB, "notAllTaken"), "not once the stick went");
    FailedFlushStore().noteFailed(a, placeA);
    check(said(placeA, "notAllTaken") && said(placeA, "notAllTakenAgain"), "the second time is told as that");
    EditSessionRegistry::setStickIdentityProbeForTesting({});

    std::error_code ec;
    fs::remove_all(scratch, ec);
    std::cout << (failures == 0 ? "failed_flushes_test: ok\n" : "failed_flushes_test: FAILED\n");
    return failures == 0 ? 0 : 1;
}
