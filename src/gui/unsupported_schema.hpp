// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <djinterop/engine/engine_schema.hpp>

#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/download_page.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/presence.hpp"

#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <utility>

namespace seabass::gui
{

// The version a failed read names when libdjinterop refuses an Engine
// library whose database version it does not read: its message is
// "Unsupported schema: 3.0.4", sometimes behind a prefix of ours or its
// own ("unsupported_database: ..."). Nothing else counts: a damaged or
// unreadable library says other words and keeps them.
inline std::optional<QString> unsupportedSchemaVersion(const QString &what)
{
    static const QRegularExpression pattern(QStringLiteral("unsupported schema:?\\s*([0-9]+(?:\\.[0-9]+)+)"),
                                            QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = pattern.match(what);
    if (!match.hasMatch()) {
        return std::nullopt;
    }
    return match.captured(1);
}

// How a refused database version relates to the ones this Seabass reads.
// libdjinterop throws the same sentence for all three.
enum class SchemaRelation
{
    Newer,    // above the latest it reads: newer player software
    Older,    // below the oldest it reads
    Unknown,  // between the oldest and the latest, but not one it reads
};

namespace detail
{
using SchemaVersion = std::array<int, 3>;

// "3.0.2", "3.1" (missing parts are 0) or libdjinterop's "1.18.0 (OS)".
// A part that is not a number: no version.
inline std::optional<SchemaVersion> parseSchemaVersion(const QString &text)
{
    SchemaVersion v{0, 0, 0};
    const QStringList parts = text.section(QLatin1Char(' '), 0, 0).split(QLatin1Char('.'));
    for (qsizetype i = 0; i < 3 && i < parts.size(); ++i) {
        bool ok = false;
        const int part = parts.at(i).toInt(&ok);
        if (!ok) {
            return std::nullopt;
        }
        v[static_cast<size_t>(i)] = part;
    }
    return v;
}

inline SchemaVersion readableVersion(djinterop::engine::engine_schema schema)
{
    return parseSchemaVersion(QString::fromStdString(djinterop::engine::to_string(schema))).value_or(SchemaVersion{});
}

inline QString readableVersionText(djinterop::engine::engine_schema schema)
{
    return QString::fromStdString(djinterop::engine::to_string(schema)).section(QLatin1Char(' '), 0, 0);
}

// The oldest database version libdjinterop reads.
inline djinterop::engine::engine_schema oldestSchema()
{
    using namespace djinterop::engine;
    return *std::min_element(supported_schemas.begin(), supported_schemas.end(),
                             [](engine_schema a, engine_schema b) { return readableVersion(a) < readableVersion(b); });
}

// The database version, and the player software that writes it when
// libdjinterop says so ("3.0.2 (Engine DJ Desktop/OS 4.5.0/5.0.x)").
inline QString describeReadable(djinterop::engine::engine_schema schema)
{
    return QStringLiteral("%1 (%2)")
        .arg(readableVersionText(schema), QString::fromStdString(djinterop::engine::to_application_version_string(schema)));
}
}  // namespace detail

inline SchemaRelation schemaRelation(const QString &version)
{
    using namespace djinterop::engine;
    const auto v = detail::parseSchemaVersion(version);
    if (!v) {
        return SchemaRelation::Unknown;
    }
    if (*v > detail::readableVersion(latest_schema)) {
        return SchemaRelation::Newer;
    }
    if (*v < detail::readableVersion(detail::oldestSchema())) {
        return SchemaRelation::Older;
    }
    return SchemaRelation::Unknown;
}

// What this Seabass reads, from what libdjinterop reads.
inline QString schemaRangeText(SchemaRelation relation)
{
    using namespace djinterop::engine;
    if (relation == SchemaRelation::Newer) {
        return QStringLiteral("This Seabass reads Engine libraries up to database version %1.").arg(detail::describeReadable(latest_schema));
    }
    return QStringLiteral("This Seabass reads Engine libraries from database version %1 up to %2.")
        .arg(detail::describeReadable(detail::oldestSchema()), detail::describeReadable(latest_schema));
}

// Where the refused library was being read, which decides the first
// sentence: what it is called and what is said about changes.
enum class ReadSite {
    Stick,      // a stick's own library; the read leaves it as it was
    Backup,     // a stick backup read for a preview; writes nothing
    Operation,  // the check of a restored or cloned library, after its files were copied
};

inline QString readSiteSentence(ReadSite site)
{
    switch (site) {
    case ReadSite::Stick:
        break;
    case ReadSite::Backup:
        return QStringLiteral("Seabass cannot open the Engine library in this backup. Nothing was changed.");
    case ReadSite::Operation:
        return QStringLiteral("Seabass copied the backup to the target, but cannot open its Engine library to check it.");
    }
    return QStringLiteral("Seabass cannot open the Engine library on this stick. Nothing on the stick was changed.");
}

// How a library is brought up to date, by where it is read.
inline QString readSiteOpening(ReadSite site)
{
    switch (site) {
    case ReadSite::Backup:  // said whole by backupRestoreSentence(), never through here
    case ReadSite::Operation:
        return QStringLiteral("Opening the target stick once in Engine DJ, or on the player,");
    case ReadSite::Stick:
        break;
    }
    return QStringLiteral("Opening the stick once in Engine DJ, or on the player,");
}

// True when the refusal is for a library newer than this Seabass reads:
// the one case where looking for a newer Seabass helps. ScanController
// asks this for the dialog's Check for updates button.
inline bool isNewerSchemaError(const QString &what)
{
    const auto version = unsupportedSchemaVersion(what);
    return version && schemaRelation(*version) == SchemaRelation::Newer;
}

// Where the newer case goes next on a surface with no button (a log, the
// command line, a line in a list). The dialogs have a button instead.
inline QString checkForUpdatesSentence()
{
    return QStringLiteral("Click Check Now in Preferences, System, Updates, or get the latest from %1.").arg(seabassDownloadPage());
}

// What to do with a backup whose library is too old or not known.
inline QString backupRestoreSentence()
{
    return QStringLiteral("Restoring the backup and opening it in Engine DJ once will likely make it readable in Seabass.");
}

// What the dialog says instead of the reader's words: what happened and
// what was touched, why, and where next, calm and with no dash. With
// `button` the newer case ends at "A newer Seabass may be able to read
// it." because the dialog carries a Check for updates button; without it
// (the default) the where-next is spelled out.
inline QString unsupportedSchemaMessage(const QString &version, ReadSite site = ReadSite::Stick, bool button = false)
{
    const SchemaRelation relation = schemaRelation(version);
    const QString range = schemaRangeText(relation);
    const QString what = readSiteSentence(site);
    const QString opening = readSiteOpening(site);
    switch (relation) {
    case SchemaRelation::Newer: {
        const QString message = QStringLiteral(
                                    "%1 It was written by newer player software than this version of Seabass knows "
                                    "(database version %2). %3 A newer Seabass may be able to read it.")
                                    .arg(what, version, range);
        return button ? message : message + QLatin1Char(' ') + checkForUpdatesSentence();
    }
    case SchemaRelation::Older:
        if (site == ReadSite::Backup) {
            return QStringLiteral("%1 It is older than this version of Seabass reads (database version %2). %3 %4")
                .arg(what, version, range, backupRestoreSentence());
        }
        return QStringLiteral(
                   "%1 It is older than this version of Seabass reads (database version %2). %3 "
                   "%4 brings the library up to date, "
                   "and Seabass can read it after that.")
            .arg(what, version, range, opening);
    case SchemaRelation::Unknown:
        break;
    }
    if (site == ReadSite::Backup) {
        return QStringLiteral("%1 It has a database version that Seabass does not know (%2). %3 %4")
            .arg(what, version, range, backupRestoreSentence());
    }
    return QStringLiteral(
               "%1 It has a database version that Seabass does not know (%2). %3 "
               "%4 may bring the library up to date, "
               "and a newer Seabass may also know this version.")
        .arg(what, version, range, opening);
}

// The title for the same case.
inline QString unsupportedSchemaTitle(const QString &version)
{
    switch (schemaRelation(version)) {
    case SchemaRelation::Newer:
        return QStringLiteral("This library is newer than Seabass");
    case SchemaRelation::Older:
        return QStringLiteral("This library is older than Seabass reads");
    case SchemaRelation::Unknown:
        break;
    }
    return QStringLiteral("Seabass does not know this library version");
}

// A std::filesystem or I/O error that means the drive went away or is not
// answering ("last_write_time: A device which does not exist was specified"
// on Windows, "No such device" or "Input/output error" elsewhere, SQLite's
// "disk I/O error"). Matched on the system's own wording; issue #287. Says
// nothing yet about WHICH of the two it is: see readFailureMessage().
inline bool looksLikeDeviceError(const QString &what)
{
    for (const char *needle : {"device which does not exist", "No such device", "Input/output error",
                               "disk I/O error", "device is not ready", "device is not connected"}) {
        if (what.contains(QLatin1String(needle), Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}

// Only the scan page promises the refill: it retries by itself when the
// stick is back.
inline QString stickGoneMessage()
{
    return QStringLiteral(
        "The USB stick was removed while Seabass was reading it, so this page could not finish. "
        "Plug the stick back in and the list will fill again by itself.");
}

inline QString failingDriveMessage()
{
    return QStringLiteral(
        "The USB stick stopped answering while Seabass was reading it, so this page could not finish. "
        "The stick may be failing or loosely connected. Plug it in again, try another port, then open "
        "the page again.");
}

// What to show for a read that threw `what`: a device error is "removed"
// only when the stick's folder is really gone, else it is a drive that is
// there and failing.
inline QString readFailureMessage(const QString &what, bool stickFolderGone)
{
    if (!looksLikeDeviceError(what)) {
        return what;
    }
    return stickFolderGone ? stickGoneMessage() : failingDriveMessage();
}

// Every place that puts a library reader's error on screen goes through
// this: the unsupported-schema refusal is said in Seabass's words, any
// other error keeps its own text.
inline QString userFacingReadError(const QString &what, ReadSite site = ReadSite::Stick, bool button = false)
{
    if (const auto version = unsupportedSchemaVersion(what)) {
        return unsupportedSchemaMessage(*version, site, button);
    }
    return what;
}

// Engine's tracks were read and its playlists were not (#643): every track
// then looks as if the DJ had taken it out of them. `consequence` finishes
// "..., so ": what was not done for that reason. `whose`: the stick, where a
// page has two. `also`: what is true instead where the rest goes on.
inline QString enginePlaylistsUnreadMessage(const std::string &why, const QString &consequence,
                                            const QString &whose = QStringLiteral("this stick's"),
                                            const QString &also = QStringLiteral("Nothing was changed."))
{
    return QStringLiteral("The songs in the playlists of %3 Engine Library could not be read (%1), so %2. "
                          "%4 Try again; if it says the same, that library is damaged: restore the "
                          "stick from a backup, or export your playlists to it again from Engine DJ.")
        .arg(QString::fromStdString(why), consequence, whose, also);
}

// #232 S7c: the pages that only read the stick say a pull as one. Once
// the path the read was given (the stick, or a catalog on it) is gone,
// any error says the stick was pulled out: what a pulled stick throws
// depends on the reader and the moment ("unable to open database file",
// "malformed", a short read), not only the device errors above. With the
// path still there it is a drive that stopped answering, or the error
// keeps its own words; a schema refusal is always said as one.
// Whether a path on the stick is gone: the one place the read-only pages
// and Compact ask it (#232 S7c). Only a clean "not found" is gone; a path
// that cannot be looked at keeps its read error, which may say the drive
// is failing.
inline bool stickPathGone(const QString &path)
{
    return infrastructure::lookAt(pathFromQString(path)).notThere();
}

inline QString stickPulledMessage()
{
    return QStringLiteral(
        "The USB Stick was pulled out while Seabass was reading it, so this could not finish. "
        "Plug it in again and start again.");
}

inline QString stickReadError(const QString &what, const QString &pathOnStick, ReadSite site = ReadSite::Stick)
{
    const QString shown = userFacingReadError(what, site);
    if (shown != what || pathOnStick.isEmpty()) {
        return shown;
    }
    if (stickPathGone(pathOnStick)) {
        return stickPulledMessage();
    }
    return looksLikeDeviceError(what) ? failingDriveMessage() : what;
}

// A read error behind a prefix ("Could not read the backup: "): the
// schema refusal is a whole message of its own and goes without it.
inline QString prefixedReadError(const QString &prefix, const QString &what, ReadSite site = ReadSite::Stick)
{
    const QString shown = userFacingReadError(what, site);
    return shown == what ? prefix + what : shown;
}

// Wraps a restored-library check so that an unsupported-schema refusal
// it throws reaches the restore or clone warnings in Seabass's words.
// Other errors pass through unchanged.
template<typename Check>
auto withSchemaWording(Check check, ReadSite site = ReadSite::Operation)
{
    return [check = std::move(check), site](const auto &root) {
        try {
            return check(root);
        } catch (const std::exception &e) {
            const QString what = QString::fromUtf8(e.what());
            if (unsupportedSchemaVersion(what)) {
                throw application::LibraryCheckMessage(userFacingReadError(what, site).toStdString());
            }
            throw;
        }
    };
}

}  // namespace seabass::gui
