// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <djinterop/engine/engine_schema.hpp>

#include "gui/download_page.hpp"

#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <algorithm>
#include <array>
#include <optional>

namespace seabass::gui
{

// The version a failed read names when libdjinterop refuses an Engine
// library whose database version it does not read: its message is
// "Unsupported schema: 3.0.3", sometimes behind a prefix of ours or its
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

// What the dialog says instead of the reader's words: what happened and
// that nothing was touched, why, and where next, calm and with no dash.
// Every read path leaves the stick as it was.
inline QString unsupportedSchemaMessage(const QString &version)
{
    const SchemaRelation relation = schemaRelation(version);
    const QString range = schemaRangeText(relation);
    const QString what = QStringLiteral("Seabass cannot open the Engine library on this stick. Nothing on the stick was changed.");
    switch (relation) {
    case SchemaRelation::Newer:
        return QStringLiteral(
                   "%1 It was written by newer player software than this version of Seabass knows "
                   "(database version %2). %3 A newer Seabass may be able to read it: "
                   "Preferences, System, Updates, Check Now looks for one, and %4 has the latest.")
            .arg(what, version, range, seabassDownloadPage());
    case SchemaRelation::Older:
        return QStringLiteral(
                   "%1 It is older than this version of Seabass reads (database version %2). %3 "
                   "Opening the stick once in Engine DJ, or on the player, brings the library up to date, "
                   "and Seabass can read it after that.")
            .arg(what, version, range);
    case SchemaRelation::Unknown:
        break;
    }
    return QStringLiteral(
               "%1 It has a database version that Seabass does not know (%2). %3 "
               "Opening the stick once in Engine DJ, or on the player, may bring the library up to date, "
               "and a newer Seabass may also know this version.")
        .arg(what, version, range);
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

// Every place that puts a library reader's error on screen goes through
// this: the unsupported-schema refusal is said in Seabass's words, any
// other error keeps its own text.
inline QString userFacingReadError(const QString &what)
{
    if (const auto version = unsupportedSchemaVersion(what)) {
        return unsupportedSchemaMessage(*version);
    }
    return what;
}

}  // namespace seabass::gui
