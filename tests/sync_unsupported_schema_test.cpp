// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Sync Cue Points' scan puts a library read error on screen through
// userFacingReadError(): libdjinterop's "Unsupported schema: 3.0.3" is said
// in Seabass's words, any other error keeps its own text. Through
// SyncController, on a catalog whose read throws, the way the page sees it.

#include <QSignalSpy>
#include <QTest>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "gui/sync_controller.hpp"
#include "gui/unsupported_schema.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::SyncController;

class SyncUnsupportedSchemaTest : public QObject
{
    Q_OBJECT
    fs::path m_scratch;
    std::unique_ptr<LibraryCatalogCache> m_cache;

    QString analyzeFailingWith(const std::string &message)
    {
        m_cache = std::make_unique<LibraryCatalogCache>(
            [message](LibraryCatalogCache::Detail, const std::string &, const std::string &, std::vector<seabass::domain::Track> &,
                      LibraryCatalogCache::StageNotes &, seabass::application::ProgressReporter &,
                      seabass::application::CancellationToken) { throw std::runtime_error(message); },
            [](const std::string &, const std::string &) { return std::chrono::system_clock::time_point{}; });
        LibraryCatalogCache::setInstanceForTesting(m_cache.get());
        const fs::path engine = m_scratch / "stick" / "Engine Library";
        fs::create_directories(engine);
        SyncController controller;
        controller.analyze(QString(), seabass::gui::pathToQString(engine), QString());
        QSignalSpy busy(&controller, &SyncController::busyChanged);
        for (int i = 0; i < 300 && controller.busy(); ++i) {
            busy.wait(100);
        }
        const QString error = controller.errorMessage();
        const bool stillBusy = controller.busy();
        LibraryCatalogCache::setInstanceForTesting(nullptr);
        return stillBusy ? QStringLiteral("STILL BUSY") : error;
    }

private slots:
    void initTestCase()
    {
        m_scratch = seabass::testing::scratchRoot() / "sync_unsupported_schema";
        fs::remove_all(m_scratch);
        fs::create_directories(m_scratch);
        seabass::testing::sandboxSeabassHome(m_scratch / "home");
        seabass::testing::sandboxSettings(m_scratch / "config");
        qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    }

    void anUnsupportedSchemaIsSaidInSeabasssWords()
    {
        const QString error = analyzeFailingWith("unsupported_database: Unsupported schema: 3.0.3");
        QCOMPARE(error, seabass::gui::unsupportedSchemaMessage(QStringLiteral("3.0.3")));
        QVERIFY(!error.contains(QStringLiteral("Unsupported schema")));
    }

    void anyOtherErrorKeepsItsOwnWords()
    {
        QCOMPARE(analyzeFailingWith("database disk image is malformed"), QStringLiteral("database disk image is malformed"));
    }
};

QTEST_GUILESS_MAIN(SyncUnsupportedSchemaTest)
#include "sync_unsupported_schema_test.moc"
