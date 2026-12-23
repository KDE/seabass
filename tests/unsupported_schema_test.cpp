// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Which failed reads are "this library is newer than Seabass", and what
// the dialog then says. Only libdjinterop's own refusal counts; a damaged
// or unreadable library keeps the reader's words.

#include <QTemporaryDir>
#include <QTest>

#include <djinterop/engine/engine_schema.hpp>

#include "gui/qt_path.hpp"
#include "gui/unsupported_schema.hpp"
#include "unlookable.hpp"

using namespace seabass::gui;

class UnsupportedSchemaTest : public QObject
{
    Q_OBJECT
private slots:
    void theVersionIsFoundInLibdjinteropsWords_data()
    {
        QTest::addColumn<QString>("what");
        QTest::addColumn<QString>("version");
        QTest::newRow("bare") << "Unsupported schema: 3.0.4" << "3.0.4";
        QTest::newRow("exception prefix") << "unsupported_database: Unsupported schema: 3.0.4" << "3.0.4";
        QTest::newRow("our prefix") << "could not read /x/Engine Library: Unsupported schema: 4.1.0 (stick)" << "4.1.0";
        QTest::newRow("lower case, no colon") << "unsupported schema 3.1" << "3.1";
    }
    void theVersionIsFoundInLibdjinteropsWords()
    {
        QFETCH(QString, what);
        QFETCH(QString, version);
        const auto found = unsupportedSchemaVersion(what);
        QVERIFY(found.has_value());
        QCOMPARE(*found, version);
    }

    void otherFailuresAreNotThis_data()
    {
        QTest::addColumn<QString>("what");
        QTest::newRow("empty") << "";
        QTest::newRow("could not open") << "could not open /x/export.pdb";
        QTest::newRow("damaged") << "database disk image is malformed";
        QTest::newRow("schema without a version") << "Unsupported schema: unknown";
        QTest::newRow("other unsupported") << "unsupported sample rate";
    }
    void otherFailuresAreNotThis()
    {
        QFETCH(QString, what);
        QVERIFY(!unsupportedSchemaVersion(what).has_value());
    }

    void theMessageIsCalmAndNamesTheVersion()
    {
        const QString message = unsupportedSchemaMessage(QStringLiteral("3.0.4"));
        QVERIFY(message.contains(QStringLiteral("3.0.4")));
        QVERIFY(message.contains(QStringLiteral("Nothing on the stick was changed")));
        QVERIFY(message.contains(QStringLiteral("newer Seabass")));
        QCOMPARE(unsupportedSchemaTitle(QStringLiteral("3.0.4")), QStringLiteral("This library is newer than Seabass"));
    }

    // libdjinterop throws the same sentence for newer, older and in-between
    // versions: only the newer one is "newer than Seabass".
    void theVersionIsPlacedAgainstWhatSeabassReads_data()
    {
        QTest::addColumn<QString>("version");
        QTest::addColumn<int>("relation");
        // 3.0.3 (Engine DJ 5.4) is read now; move this up when libdjinterop
        // learns a newer schema, here, below and in tst_ScanPageTracks.
        QTest::newRow("the latest itself, read") << "3.0.3" << int(SchemaRelation::Unknown);
        QTest::newRow("just above the latest") << "3.0.4" << int(SchemaRelation::Newer);
        QTest::newRow("a new major") << "4.0.0" << int(SchemaRelation::Newer);
        QTest::newRow("two parts, above") << "3.1" << int(SchemaRelation::Newer);
        QTest::newRow("below the oldest") << "1.5.0" << int(SchemaRelation::Older);
        QTest::newRow("far below") << "0.9.0" << int(SchemaRelation::Older);
        QTest::newRow("a gap in 2.x") << "2.19.0" << int(SchemaRelation::Unknown);
        QTest::newRow("a gap in 1.x") << "1.8.0" << int(SchemaRelation::Unknown);
        QTest::newRow("a gap after 2.x") << "2.21.3" << int(SchemaRelation::Unknown);
    }
    void theVersionIsPlacedAgainstWhatSeabassReads()
    {
        QFETCH(QString, version);
        QFETCH(int, relation);
        QCOMPARE(int(schemaRelation(version)), relation);
    }

    // What happened, that nothing changed, why, what this Seabass reads,
    // and where next, in every case, and never a dash.
    void everyMessageSaysWhatWhyAndWhereNext_data()
    {
        QTest::addColumn<QString>("version");
        QTest::addColumn<QString>("why");
        QTest::addColumn<QString>("next");
        QTest::addColumn<QString>("title");
        QTest::newRow("newer") << "3.0.4" << "newer player software" << "A newer Seabass may be able to read it"
                               << "This library is newer than Seabass";
        QTest::newRow("older") << "1.5.0" << "older than this version of Seabass reads" << "Opening the stick once in Engine DJ"
                               << "This library is older than Seabass reads";
        QTest::newRow("gap") << "2.19.0" << "a database version that Seabass does not know" << "Opening the stick once in Engine DJ"
                             << "Seabass does not know this library version";
    }
    void everyMessageSaysWhatWhyAndWhereNext()
    {
        QFETCH(QString, version);
        QFETCH(QString, why);
        QFETCH(QString, next);
        QFETCH(QString, title);
        const QString message = unsupportedSchemaMessage(version);
        QVERIFY2(message.contains(version), qPrintable(message));
        QVERIFY2(message.contains(why), qPrintable(message));
        QVERIFY2(message.contains(next), qPrintable(message));
        QVERIFY2(message.contains(QStringLiteral("Nothing on the stick was changed")), qPrintable(message));
        // What this Seabass reads, from libdjinterop, with the player software.
        QVERIFY2(message.contains(QStringLiteral("This Seabass reads Engine libraries")), qPrintable(message));
        const QString latest = QString::fromStdString(djinterop::engine::to_string(djinterop::engine::latest_schema));
        const QString latestPlayer = QString::fromStdString(djinterop::engine::to_application_version_string(djinterop::engine::latest_schema));
        QVERIFY2(message.contains(latest + QStringLiteral(" (") + latestPlayer + QStringLiteral(")")), qPrintable(message));
        QVERIFY2(message.startsWith(QStringLiteral("Seabass cannot open the Engine library on this stick. Nothing on the stick was changed.")),
                 qPrintable(message));
        QCOMPARE(unsupportedSchemaTitle(version), title);
        // No dash on screen, em or doubled.
        QVERIFY(!message.contains(QChar(0x2014)));
        QVERIFY(!message.contains(QStringLiteral("--")));
        QVERIFY(!unsupportedSchemaTitle(version).contains(QStringLiteral("--")));
    }
    // Newer: where to look for a newer Seabass, from the code's own words.
    void aNewerLibraryIsToldWhereToLookForANewSeabass()
    {
        // A surface without a button spells the where-next out.
        const QString message = unsupportedSchemaMessage(QStringLiteral("3.0.4"));
        QVERIFY2(message.endsWith(QStringLiteral("A newer Seabass may be able to read it. ") + checkForUpdatesSentence()), qPrintable(message));
        QVERIFY2(message.contains(QStringLiteral("Click Check Now in Preferences, System, Updates")), qPrintable(message));
        QVERIFY2(message.contains(seabassDownloadPage()), qPrintable(message));
        // A dialog with the button ends at the sentence, with no menu path.
        const QString dialog = unsupportedSchemaMessage(QStringLiteral("3.0.4"), ReadSite::Stick, true);
        QVERIFY2(dialog.endsWith(QStringLiteral("A newer Seabass may be able to read it.")), qPrintable(dialog));
        QVERIFY2(!dialog.contains(QStringLiteral("Preferences")) && !dialog.contains(QStringLiteral("Check Now")), qPrintable(dialog));
        QVERIFY2(!dialog.contains(seabassDownloadPage()), qPrintable(dialog));
        QCOMPARE(userFacingReadError(QStringLiteral("Unsupported schema: 3.0.4"), ReadSite::Stick, true), dialog);
        QVERIFY(seabassDownloadPage().startsWith(QStringLiteral("https://")));
        QVERIFY(!unsupportedSchemaMessage(QStringLiteral("1.5.0")).contains(seabassDownloadPage()));
    }
    // The flag the dialogs ask instead of matching the text.
    void onlyANewerSchemaRefusalOffersAnUpdateCheck()
    {
        QVERIFY(isNewerSchemaError(QStringLiteral("unsupported_database: Unsupported schema: 3.0.4")));
        QVERIFY(!isNewerSchemaError(QStringLiteral("Unsupported schema: 1.5.0")));
        QVERIFY(!isNewerSchemaError(QStringLiteral("Unsupported schema: 2.19.0")));
        QVERIFY(!isNewerSchemaError(QStringLiteral("disk full")));
        QVERIFY(!isNewerSchemaError(QString()));
    }
    void aVersionThatIsNotANumberIsUnknown()
    {
        QCOMPARE(int(schemaRelation(QStringLiteral("x.y"))), int(SchemaRelation::Unknown));
    }
    void onlyAnOlderOrUnknownVersionIsNotToldToUpdateSeabass()
    {
        QVERIFY(!unsupportedSchemaMessage(QStringLiteral("1.5.0")).contains(QStringLiteral("newer Seabass may")));
        QVERIFY(!unsupportedSchemaMessage(QStringLiteral("2.19.0")).contains(QStringLiteral("newer Seabass may be able")));
        QVERIFY(!unsupportedSchemaMessage(QStringLiteral("1.5.0")).contains(QStringLiteral("newer player software")));
    }

    // The one helper every screen goes through.
    void userFacingReadErrorRewritesOnlyTheSchemaRefusal()
    {
        QCOMPARE(userFacingReadError(QStringLiteral("unsupported_database: Unsupported schema: 3.0.4")),
                 unsupportedSchemaMessage(QStringLiteral("3.0.4")));
        QCOMPARE(userFacingReadError(QStringLiteral("Unsupported schema: 1.5.0")), unsupportedSchemaMessage(QStringLiteral("1.5.0")));
        QCOMPARE(userFacingReadError(QStringLiteral("database disk image is malformed")), QStringLiteral("database disk image is malformed"));
        QCOMPARE(userFacingReadError(QString()), QString());
        QCOMPARE(userFacingReadError(QStringLiteral("Unsupported schema: unknown")), QStringLiteral("Unsupported schema: unknown"));
    }

    // Issue #287: a drive that went away mid-read is said plainly, not as
    // the system's raw filesystem error.
    void aPulledStickIsSaidPlainly()
    {
        const QString raw = QStringLiteral("last_write_time: A device which does not exist was specified");
        QVERIFY(looksLikeDeviceError(raw));
        QVERIFY(looksLikeDeviceError(QStringLiteral("last_write_time: No such device")));
        QVERIFY(!looksLikeDeviceError(QStringLiteral("database disk image is malformed")));
        // The folder is gone: removed. Still there: a failing drive.
        QCOMPARE(readFailureMessage(raw, true), stickGoneMessage());
        QCOMPARE(readFailureMessage(raw, false), failingDriveMessage());
        QVERIFY(stickGoneMessage().contains(QStringLiteral("Plug the stick back in")));
        QVERIFY(failingDriveMessage().contains(QStringLiteral("open the page again")));
        QVERIFY(!stickGoneMessage().contains(QStringLiteral("--")));
        // Any other error is untouched, and the shared helper no longer maps device errors.
        QCOMPARE(readFailureMessage(QStringLiteral("database disk image is malformed"), true),
                 QStringLiteral("database disk image is malformed"));
        QCOMPARE(userFacingReadError(raw), raw);
    }

    // #232 S7c: a read-only page whose stick was pulled says so, whatever
    // the reader threw; with the stick there, a device error is a failing
    // drive and any other error keeps its words.
    void aReadOnlyPageSaysThePull()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString there = dir.path();
        const QString gone = dir.path() + QStringLiteral("/no-such-stick/PIONEER/rekordbox/export.pdb");
        const QString malformed = QStringLiteral("database disk image is malformed");
        const QString device = QStringLiteral("last_write_time: No such device");
        QCOMPARE(stickReadError(malformed, gone), stickPulledMessage());
        QCOMPARE(stickReadError(device, gone), stickPulledMessage());
        QCOMPARE(stickReadError(device, there), failingDriveMessage());
        QCOMPARE(stickReadError(malformed, there), malformed);
        QCOMPARE(stickReadError(malformed, QString()), malformed);
        QCOMPARE(stickReadError(QStringLiteral("Unsupported schema: 3.0.4"), gone),
                 unsupportedSchemaMessage(QStringLiteral("3.0.4"), ReadSite::Stick));
        QVERIFY(stickPulledMessage().contains(QStringLiteral("pulled out")));
        QVERIFY(!stickPulledMessage().contains(QStringLiteral("--")));
        QVERIFY(!stickPulledMessage().contains(QChar(0x2014)));
        // A path that cannot be looked at is not a pulled stick: its error
        // keeps its own words, or says the drive is failing.
        const QString unlookable = dir.path() + QStringLiteral("/loop");
        if (seabass::testing::makeUnlookable(seabass::gui::pathFromQString(unlookable))) {
            QVERIFY(!stickPathGone(unlookable));
            QCOMPARE(stickReadError(malformed, unlookable), malformed);
            QCOMPARE(stickReadError(device, unlookable), failingDriveMessage());
        }
    }

    // Each site says what it can honestly claim: a read leaves things as
    // they were, the check after a restore says the files were written.
    void theWordsFitWhereTheLibraryWasRead()
    {
        const QString refusal = QStringLiteral("Unsupported schema: 3.0.4");
        const QString older = QStringLiteral("Unsupported schema: 1.5.0");

        const QString operation = userFacingReadError(refusal, ReadSite::Operation);
        QVERIFY2(operation.startsWith(QStringLiteral("Seabass copied the backup to the target, but cannot open its Engine library to check it.")),
                 qPrintable(operation));
        QVERIFY2(operation.contains(QStringLiteral("3.0.4")), qPrintable(operation));
        QVERIFY2(!operation.contains(QStringLiteral("Nothing")), qPrintable(operation));
        QVERIFY2(operation.contains(QStringLiteral("A newer Seabass may be able to read it")), qPrintable(operation));
        QVERIFY2(userFacingReadError(older, ReadSite::Operation).contains(QStringLiteral("Opening the target stick once in Engine DJ")),
                 "an older library names a next step");

        const QString backup = userFacingReadError(refusal, ReadSite::Backup);
        QVERIFY2(backup.startsWith(QStringLiteral("Seabass cannot open the Engine library in this backup. Nothing was changed.")), qPrintable(backup));
        const QString backupOlder = userFacingReadError(older, ReadSite::Backup);
        const QString sentence = QStringLiteral("Restoring the backup and opening it in Engine DJ once will likely make it readable in Seabass.");
        QVERIFY2(backupOlder.endsWith(sentence), qPrintable(backupOlder));
        QVERIFY2(userFacingReadError(QStringLiteral("Unsupported schema: 2.19.0"), ReadSite::Backup).endsWith(sentence), "unknown too");
        QVERIFY2(!backupOlder.contains(QStringLiteral("making a new backup")), qPrintable(backupOlder));
        QVERIFY2(!backup.contains(QStringLiteral("Restoring the backup")), "a newer backup is not told to restore it");
        QVERIFY2(!backupOlder.contains(QStringLiteral("Opening the stick")), qPrintable(backupOlder));

        const QString stick = userFacingReadError(older);
        QVERIFY2(stick.startsWith(QStringLiteral("Seabass cannot open the Engine library on this stick. Nothing on the stick was changed.")), qPrintable(stick));
        QVERIFY2(stick.contains(QStringLiteral("Opening the stick once")), qPrintable(stick));

        // The default stays the stick, and other errors stay the reader's.
        QCOMPARE(userFacingReadError(refusal), unsupportedSchemaMessage(QStringLiteral("3.0.4")));
        for (const ReadSite site : {ReadSite::Stick, ReadSite::Backup, ReadSite::Operation}) {
            QCOMPARE(userFacingReadError(QStringLiteral("disk full"), site), QStringLiteral("disk full"));
            for (const char *version : {"3.0.4", "1.5.0", "2.19.0"}) {
                const QString m = unsupportedSchemaMessage(QString::fromLatin1(version), site);
                QVERIFY2(!m.contains(QChar(0x2014)) && !m.contains(QString(2, QLatin1Char(0x2d))), qPrintable(m));
            }
        }
    }

    void aPrefixIsDroppedForTheWholeMessageOnly()
    {
        const QString prefix = QStringLiteral("Could not read the backup: ");
        QCOMPARE(prefixedReadError(prefix, QStringLiteral("disk full"), ReadSite::Backup), prefix + QStringLiteral("disk full"));
        QCOMPARE(prefixedReadError(prefix, QStringLiteral("Unsupported schema: 3.0.4"), ReadSite::Backup),
                 unsupportedSchemaMessage(QStringLiteral("3.0.4"), ReadSite::Backup));
    }

    // What the restore and clone warnings carry when the check of the
    // restored library meets a version it does not read.
    void theRestoredLibraryCheckSaysItInSeabassWords()
    {
        auto refuses = [](const std::string &) -> int { throw std::runtime_error("unsupported_database: Unsupported schema: 3.0.4"); };
        const auto wrapped = withSchemaWording(refuses);
        try {
            wrapped(std::string("/target"));
            QFAIL("the check should have thrown");
        } catch (const std::exception &e) {
            QVERIFY(dynamic_cast<const seabass::application::LibraryCheckMessage *>(&e) != nullptr);
            QCOMPARE(QString::fromUtf8(e.what()), unsupportedSchemaMessage(QStringLiteral("3.0.4"), ReadSite::Operation));
        }

        auto other = [](const std::string &) -> int { throw std::runtime_error("database disk image is malformed"); };
        try {
            withSchemaWording(other)(std::string("/target"));
            QFAIL("the check should have thrown");
        } catch (const std::exception &e) {
            QCOMPARE(QString::fromUtf8(e.what()), QStringLiteral("database disk image is malformed"));
        }
        QCOMPARE(withSchemaWording([](const std::string &) { return 7; })(std::string("/target")), 7);
    }
};

QTEST_APPLESS_MAIN(UnsupportedSchemaTest)
#include "unsupported_schema_test.moc"
