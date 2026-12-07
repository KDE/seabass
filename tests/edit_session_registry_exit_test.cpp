// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The registry EditSessionRegistry::instance() makes is a static: it goes
// when the process exits, after every static made later than it. The
// first stateChanged it emits makes StickReadSnapshots, so that one is
// gone first; a session releasing its lock as the registry is destroyed
// then told it so, through the lambda in the registry's constructor, and
// locked a destroyed mutex. libc++ reports that as "mutex lock failed",
// and in a destructor that is std::terminate (#188): every test that
// left a lock held at exit read as "Subprocess aborted" on macOS, whatever
// it had printed. glibc says nothing, so the Linux suite never saw it.
//
// Here: the one registry, a session with work staged (so the lock is
// held), and main() returns with it. Passing is the process ending with
// status 0.

#include <QCoreApplication>
#include <QString>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>

#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;
namespace fs = std::filesystem;

namespace
{

class NoopChange : public seabass::gui::PendingChange
{
public:
    explicit NoopChange(QString id) : m_id(std::move(id)) {}
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("nothing"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    seabass::gui::ChangeOutcome apply(seabass::gui::SaveContext &) override
    {
        return seabass::gui::ChangeOutcome::success();
    }

private:
    QString m_id;
};

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    // The registry's lock cookies go under SEABASS_HOME: this process's
    // own scratch, set before the registry is made.
    const fs::path home = seabass::testing::scratchRoot() / "edit_session_registry_exit";
    fs::remove_all(home);
    fs::create_directories(home);
    qputenv("SEABASS_HOME", QByteArray::fromStdString(seabass::pathToUtf8(home)));
    QCoreApplication app(argc, argv);

    EditSessionRegistry *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->openSession(QStringLiteral("exit-test-library"), QStringLiteral("EXIT"));
    assert(session != nullptr);
    assert(session->stage(std::make_unique<NoopChange>(QStringLiteral("exit:1"))));
    assert(session->lockHeld());
    // Made after the registry, as the stateChanged above made it: the
    // statics go in reverse, so this one is gone when the registry is.
    (void)seabass::infrastructure::StickReadSnapshots::instance();
    assert(registry->anyEditing());

    std::cout << "edit_session_registry_exit_test: a lock held while the process exits\n";
    return 0;
}
