// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "track_edit_controller.hpp"

#include <QDebug>
#include <QSet>
#include <QRegularExpression>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

#include "application/genre_spelling.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/future_result.hpp"

namespace seabass::gui
{

namespace
{
// A failed read is kept as its reason alone, without a closing full stop.
// The pane's text is the reason and what follows from it, put together
// here and nowhere else; the row's "why" is the reason as a sentence.
const char *const kConsequence = ", so nothing can be changed here.";

QString paneText(const QString &reason)
{
    return reason + QLatin1String(kConsequence);
}

QString reasonSentence(const QString &reason)
{
    return reason + QLatin1Char('.');
}

// One row's value of `field`, as the pane says it.
QString valueText(TrackField field, const CatalogRows &rows, std::size_t row)
{
    if (field == TrackField::Comment) {
        const QString comment = row < rows.comments.size() ? QString::fromStdString(rows.comments[row]).trimmed() : QString();
        return comment.isEmpty() ? QStringLiteral("no comment") : comment;
    }
    if (field == TrackField::Genre) {
        // Never "no genre" for one Seabass cannot read (#370).
        if (!rows.genresReadable) {
            return QStringLiteral("a genre Seabass cannot read");
        }
        const QString genre = row < rows.genres.size() ? QString::fromStdString(rows.genres[row]) : QString();
        return genre.isEmpty() ? QStringLiteral("no genre") : genre;
    }
    const int stars = row < rows.ratings.size() ? rows.ratings[row].value_or(0) : 0;
    return stars == 0 ? QStringLiteral("no rating")
        : stars == 1 ? QStringLiteral("1 star")
                     : QStringLiteral("%1 stars").arg(stars);
}

// What the stick holds for `field`: each value with the libraries that
// hold it.
using HeldValues = std::vector<std::pair<QString, QStringList>>;

HeldValues heldValues(TrackField field, const TrackRows &rows)
{
    HeldValues held;
    for (const auto &[format, catalog] : {std::pair<const char *, const CatalogRows *>{"rekordbox", &rows.rekordbox},
                                          std::pair<const char *, const CatalogRows *>{"onelibrary", &rows.oneLibrary},
                                          std::pair<const char *, const CatalogRows *>{"engine", &rows.engine}}) {
        for (std::size_t row = 0; row < catalog->ids.size(); ++row) {
            const QString value = valueText(field, *catalog, row);
            auto at = std::find_if(held.begin(), held.end(), [&](const auto &h) { return h.first == value; });
            if (at == held.end()) {
                held.emplace_back(value, QStringList());
                at = std::prev(held.end());
            }
            if (const QString library = formatLabel(format); !at->second.contains(library)) {
                at->second << library;
            }
        }
    }
    return held;
}

// One value, or each with its libraries.
QString heldText(const HeldValues &held)
{
    QStringList parts;
    for (const auto &[value, libraries] : held) {
        parts << (held.size() == 1 ? value : value + QStringLiteral(" in ") + libraries.join(QStringLiteral(" and ")));
    }
    return parts.join(QStringLiteral(", "));
}

QString stickNowText(TrackField field, const TrackRows &rows)
{
    return QStringLiteral("On the stick now: ") + heldText(heldValues(field, rows));
}

// A comment on one line, cut where a message has no room for more.
QString cutComment(const QString &comment)
{
    constexpr qsizetype Longest = 60;
    const QString line = comment.simplified();
    if (line.size() <= Longest) {
        return line;
    }
    QString cut = line.left(Longest - 1);
    if (cut.back().isHighSurrogate()) {
        cut.chop(1);
    }
    return cut.trimmed() + QStringLiteral("\u2026");
}

// The stick's value and the user's, for the message every user gets: what
// the next save would write over is said there (#425). Put together with
// +, never arg(): a comment may hold a "%1".
QString bothValuesText(const TrackFieldValue &value, const TrackRows &rows)
{
    HeldValues held = heldValues(value.field, rows);
    QString mine;
    if (value.field == TrackField::Rating) {
        const int stars = value.rating.value_or(0);
        mine = stars == 0 ? QStringLiteral("your choice of no rating is")
            : stars == 1 ? QStringLiteral("your 1 star is")
                         : QStringLiteral("your %1 stars are").arg(stars);
    } else if (value.field == TrackField::Genre) {
        const QString text = QString::fromStdString(value.text);
        mine = text.isEmpty() ? QStringLiteral("your choice of no genre is")
                              : QStringLiteral("your genre \"") + text + QStringLiteral("\" is");
        for (auto &[genre, libraries] : held) {
            if (genre != QStringLiteral("no genre") && genre != QStringLiteral("a genre Seabass cannot read")) {
                genre = QStringLiteral("the genre \"") + genre + QLatin1Char('"');
            }
        }
    } else {
        const QString text = QString::fromStdString(value.text).trimmed();
        // Two that read the same once cut are said whole.
        QStringList whole{text};
        for (const auto &[comment, libraries] : held) {
            if (!whole.contains(comment)) {
                whole << comment;
            }
        }
        QStringList cut;
        for (const QString &comment : std::as_const(whole)) {
            cut << cutComment(comment);
        }
        const bool tell = cut.removeDuplicates() == 0;
        const auto quoted = [tell](const QString &comment) -> QString {
            return QStringLiteral("comment \"") + (tell ? cutComment(comment) : comment.simplified()) + QLatin1Char('"');
        };
        mine = text.isEmpty() ? QStringLiteral("your choice of no comment is")
                              : QStringLiteral("your ") + quoted(text) + QStringLiteral(" is");
        for (auto &[comment, libraries] : held) {
            if (comment != QStringLiteral("no comment")) {
                comment = QStringLiteral("the ") + quoted(comment);
            }
        }
    }
    return QStringLiteral("The stick now has ") + heldText(held)
        + (held.size() == 1 ? QStringLiteral(", ") : QStringLiteral("; ")) + mine
        + QStringLiteral(" staged again. Save to write yours, or take it back to keep the stick's.");
}

// Whether every row on the stick holds `value` already.
bool heldEverywhere(const TrackFieldValue &value, const TrackRows &rows)
{
    for (const CatalogRows *catalog : {&rows.rekordbox, &rows.oneLibrary, &rows.engine}) {
        const auto sameText = [&](const std::vector<std::string> &held) {
            return std::all_of(held.begin(), held.end(), [&](const auto &text) { return text == value.text; });
        };
        const bool same = value.field == TrackField::Rating
            ? std::all_of(catalog->ratings.begin(), catalog->ratings.end(),
                          [&](const auto &rating) { return rating.value_or(0) == value.rating.value_or(0); })
            : sameText(value.field == TrackField::Genre ? catalog->genres : catalog->comments);
        if (!same) {
            return false;
        }
    }
    return true;
}

std::function<void()> &buildGate()
{
    static std::function<void()> gate;
    return gate;
}
}  // namespace

void TrackEditController::setIndexBuildGateForTesting(std::function<void()> gate)
{
    buildGate() = std::move(gate);
}

TrackEditController::TrackEditController(QObject *parent) : QObject(parent)
{
    m_commentLimit = trackInfo({});
    connect(&m_indexWatcher, &QFutureWatcher<IndexRead>::finished, this, [this]() {
        QString error;
        IndexRead read = takeResult(m_indexWatcher, &error);
        if (!error.isEmpty()) {
            // The raw detail is for the log, not for the pane.
            qWarning().noquote() << "track details: the read of the stick's catalogs failed:" << error;
            read.error = "Seabass could not read this stick's catalogs";
        }
        if (m_hold) {
            m_held = std::move(read);
            emit holdIndexForTestingChanged();
            return;
        }
        takeRead(std::move(read));
    });
}

// Not waited for: a read of the stick still running finishes on its own
// worker and is dropped, as the other controllers let theirs go (see
// PlaylistEditController). The task holds nothing of this object, only
// copies of the paths, and removes its own temporary copy when it ends;
// the watcher going away with this object stops listening to it.
TrackEditController::~TrackEditController() = default;

void TrackEditController::setHoldIndexForTesting(bool hold)
{
    if (m_hold == hold) {
        return;
    }
    m_hold = hold;
    emit holdIndexForTestingChanged();
    if (!m_hold && m_held) {
        IndexRead read = std::move(*m_held);
        m_held.reset();
        takeRead(std::move(read));
    }
}

void TrackEditController::takeRead(IndexRead read)
{
    if (read.generation != m_generation) {
        // Read before the stick changed: read it again. Published either
        // way: for a library with no catalog path buildIndex() settles at
        // once, and the pane must hear it rather than keep "reading".
        m_indexState = IndexState::None;
        buildIndex();
        publish();
        return;
    }
    if (read.error.empty() && read.index.valid()) {
        m_indexWanted = false;
        m_index = std::move(read.index);
        m_indexState = IndexState::Ready;
        m_indexReason.clear();
        stageLeftAloneAgain();
    } else {
        m_leftAlone.clear();
        // Not kept: the next track shown reads the stick again.
        m_indexWanted = false;
        m_index = {};
        m_indexState = IndexState::Failed;
        m_indexReason = QString::fromStdString(read.error.empty() ? std::string("Seabass could not read this stick") : read.error);
    }
    publish();
}

QString TrackEditController::cleanComment(const QString &text)
{
    QString cleaned = text;
    cleaned.replace(QRegularExpression(QStringLiteral("[\\r\\n\\t]+")), QStringLiteral(" "));
    return cleaned.trimmed();
}

QVariantMap TrackEditController::trackInfo(const QString &filePath) const
{
    QVariantMap map;
    map.insert(QStringLiteral("filePath"), filePath);
    const bool ready = m_indexState == IndexState::Ready && !filePath.isEmpty();
    map.insert(QStringLiteral("known"), ready);
    map.insert(QStringLiteral("reading"), m_indexState == IndexState::Building || m_indexState == IndexState::None);
    map.insert(QStringLiteral("failed"), m_indexState == IndexState::Failed);
    TrackRows rows;
    CommentLimit limit;
    std::string refusal;
    QString why;
    if (ready) {
        rows = m_index.rowsFor(filePath.toStdString());
        limit = m_index.limitFor(rows);
        refusal = rows.refusal();
    } else if (m_indexState == IndexState::Failed) {
        refusal = paneText(m_indexReason).toStdString();
        why = reasonSentence(m_indexReason);
    }
    // The reason a read failed, without what follows from it: for text
    // that says the consequence in its own words.
    map.insert(QStringLiteral("why"), why);
    map.insert(QStringLiteral("editable"), ready && refusal.empty());
    map.insert(QStringLiteral("refusal"), QString::fromStdString(refusal));
    map.insert(QStringLiteral("limited"), limit.limited);
    map.insert(QStringLiteral("units"), static_cast<int>(limit.units));
    map.insert(QStringLiteral("asciiOnly"), limit.asciiOnly);
    map.insert(QStringLiteral("reason"), QString::fromStdString(limit.reason));
    // The catalogs hold different comments for the track (#108).
    map.insert(QStringLiteral("commentsDiffer"), rows.commentsDisagree());
    // The genre (#370): whether Seabass can read it, and if not why and
    // what to do; whether the libraries hold different ones; the cap.
    const bool genreReadable = !ready || (rows.rekordbox.genresReadable && rows.oneLibrary.genresReadable);
    map.insert(QStringLiteral("genreReadable"), genreReadable);
    map.insert(QStringLiteral("genreUnreadable"), genreReadable ? QString() : unreadableGenreRefusal(rows));
    map.insert(QStringLiteral("genresDiffer"), ready && rows.genresDisagree());
    map.insert(QStringLiteral("maxGenreLength"), MaxGenreLength);
    return map;
}

void TrackEditController::publish()
{
    m_commentLimit = trackInfo(m_shownFile);
    emit commentLimitChanged();
}

void TrackEditController::buildIndex()
{
    if (m_indexWatcher.isRunning()) {
        // The read running was started before whatever asked for this one
        // (its generation is older): takeRead() starts again when it ends.
        // Until then the state says so: a read is under way.
        m_indexState = IndexState::Building;
        return;
    }
    if (m_rekordboxPath.isEmpty() && m_enginePath.isEmpty()) {
        // Nothing to read, ever: a library with neither catalog's path.
        // An answer, not "still reading": the pane says nothing can be
        // changed here, and why.
        m_index = {};
        m_indexState = IndexState::Failed;
        m_indexReason = QStringLiteral("This library has no rekordbox or Engine catalog on a stick");
        return;
    }
    m_indexState = IndexState::Building;
    if (m_session && m_session->writing()) {
        // Not while a save writes the catalogs: saveFinished reads them.
        return;
    }
    ++m_builds;
    const QString rekordbox = m_rekordboxPath;
    const QString engine = m_enginePath;
    const int generation = m_generation;
    const std::function<void()> gate = buildGate();
    m_indexWatcher.setFuture(QtConcurrent::run([rekordbox, engine, generation, gate]() {
        IndexRead read;
        read.generation = generation;
        if (gate) {
            gate();
        }
        try {
            read.index = buildStickPathIndex(rekordbox, engine);
        } catch (const StickReadError &e) {
            // The pane says which catalog in a sentence; the detail is for
            // the log.
            qWarning().noquote() << "track details: could not read the" << QString::fromStdString(e.catalog())
                                 << "on" << rekordbox << engine << ":" << e.what();
            read.error = "Seabass could not read the " + e.catalog() + " on this stick";
        } catch (const std::exception &e) {
            qWarning().noquote() << "track details: could not read" << rekordbox << engine << ":" << e.what();
            read.error = "Seabass could not read this stick";
        } catch (...) {
            read.error = "Seabass could not read this stick";
        }
        return read;
    }));
}

void TrackEditController::invalidate()
{
    ++m_generation;
    m_index = {};
    m_indexState = IndexState::None;
    m_held.reset();
    emit holdIndexForTestingChanged();
    // Read again for a track shown, or for a click that waits for the read.
    if (!m_shownFile.isEmpty() || m_indexWanted) {
        buildIndex();
    }
    publish();
}

void TrackEditController::readIndex(const QString &rekordboxPath, const QString &enginePath)
{
    m_indexWanted = true;
    attachSession(rekordboxPath, enginePath, false);
    if (rekordboxPath != m_rekordboxPath || enginePath != m_enginePath) {
        m_rekordboxPath = rekordboxPath;
        m_enginePath = enginePath;
        m_leftAlone.clear();
        ++m_generation;
        m_index = {};
        m_indexState = IndexState::None;
        m_held.reset();
    }
    if (m_indexState == IndexState::None) {
        buildIndex();
        publish();
    }
}

void TrackEditController::lookUpTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath)
{
    setErrorMessage({});
    // The session is watched from the first track shown, so an edit left
    // open in a field is staged before any save of this stick.
    attachSession(rekordboxPath, enginePath, false);
    m_shownFile = filePath;
    if (rekordboxPath != m_rekordboxPath || enginePath != m_enginePath) {
        m_rekordboxPath = rekordboxPath;
        m_enginePath = enginePath;
        m_leftAlone.clear();
        invalidate();
        return;
    }
    // A failed read is not retried for every track shown: only on the
    // events that can change it (invalidate()).
    if (m_indexState == IndexState::None) {
        buildIndex();
    }
    publish();
}

void TrackEditController::noteDroppedComment(const QString &title)
{
    const QString said = QStringLiteral("The comment typed for \"%1\" was not staged.").arg(title);
    setErrorMessage(m_lastRefusal.isEmpty() ? said : said + QLatin1Char(' ') + m_lastRefusal);
}

void TrackEditController::noteDroppedGenre(const QString &title, bool afterComment)
{
    QString said = QStringLiteral("The genre typed for \"%1\" was not staged.").arg(title);
    if (!m_lastRefusal.isEmpty()) {
        said += QLatin1Char(' ') + m_lastRefusal;
    }
    // After noteDroppedComment(): both are said.
    setErrorMessage(afterComment && !m_errorMessage.isEmpty() ? m_errorMessage + QLatin1Char(' ') + said : said);
}

bool TrackEditController::answer(const QString &filePath, TrackRows &rows, CommentLimit &limit, QString &why) const
{
    if (m_indexState != IndexState::Ready) {
        why = m_indexState == IndexState::Failed ? paneText(m_indexReason) : QStringLiteral("Seabass is still reading the stick.");
        return false;
    }
    rows = m_index.rowsFor(filePath.toStdString());
    limit = m_index.limitFor(rows);
    return true;
}

bool TrackEditController::attachSession(const QString &rekordboxPath, const QString &enginePath, bool reportMissing)
{
    auto *registry = EditSessionRegistry::instance();
    const QString any = rekordboxPath.isEmpty() ? enginePath : rekordboxPath;
    LibraryEditSession *session = any.isEmpty() ? nullptr : registry->sessionFor(registry->libraryIdForPath(any));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        m_session = session;
        m_leftAlone.clear();
        // Another stick's session: its batches are not this one's (R4-M1).
        m_genreBatches.clear();
        if (m_session) {
            connect(m_session, &LibraryEditSession::aboutToSave, this, [this]() {
                emit saveStarting();
                // A read running now overlaps the save: it is not used.
                if (m_indexWatcher.isRunning()) {
                    ++m_generation;
                }
            });
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &changeId) {
                const auto it = m_staged.find(changeId);
                if (it == m_staged.end()) {
                    return;
                }
                const TrackFieldValue value = it->second;
                const QString file = m_files[changeId];
                // Once only: staged again already, it is named and no more.
                const bool again = m_stagedAgain.erase(changeId) > 0;
                if (m_session->lastChangedSinceStagedIds().contains(changeId)) {
                    m_foundOther = true;
                    if (!again && !leaving()) {
                        m_leftAlone[changeId] = {value, file, m_names[changeId]};
                    }
                }
                m_staged.erase(it);
                m_files.erase(changeId);
                // Written or left alone, no batch's any more: one left alone
                // and staged again is a staging of its own (R5-S1).
                m_stageSerial.erase(changeId);
                // Off the list either way; shown as saved only when written.
                if (!m_session->lastSkippedIds().contains(changeId)) {
                    emit fieldSaved(file,
                                    value.field == TrackField::Rating  ? QStringLiteral("rating")
                                    : value.field == TrackField::Genre ? QStringLiteral("genre")
                                                                       : QStringLiteral("comment"),
                                    value.rating.value_or(-1), QString::fromStdString(value.text));
                    ++m_applied;
                }
                ++m_pendingRevision;
                emit pendingChanged();
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &) {
                // The batches stay: a save that failed or was rolled back
                // keeps every change staged, and each batch its one Undo.
                // What was written or left alone left m_staged, so no batch
                // owns it any more (R5-S1).
                const bool rescan = m_applied > 0 || m_foundOther;
                m_applied = 0;
                m_foundOther = false;
                // Read whether or not a track is shown.
                m_indexWanted = m_indexWanted || !m_leftAlone.empty();
                // Any save of this stick, this page's or not, Undo Last
                // Save too: the catalogs may have changed.
                invalidate();
                if (rescan) {
                    emit tracksSaved();
                }
            });
            connect(m_session, &LibraryEditSession::stickPresenceChanged, this, [this]() {
                m_leftAlone.clear();
                invalidate();
            });
            connect(m_session, &LibraryEditSession::changesDiscarded, this, [this]() { forgetAll(); });
            // A change taken back elsewhere (the session's own unstage).
            connect(m_session, &LibraryEditSession::pendingChanged, this, [this]() {
                if (m_session->writing()) {
                    return;
                }
                if (m_session->hasChange(QStringLiteral("undo:last-save"))) {
                    m_leftAlone.clear();
                }
                bool dropped = false;
                for (auto it = m_staged.begin(); it != m_staged.end();) {
                    if (!m_session->hasChange(it->first)) {
                        m_files.erase(it->first);
                        m_stagedAgain.erase(it->first);
                        m_stageSerial.erase(it->first);
                        it = m_staged.erase(it);
                        dropped = true;
                    } else {
                        ++it;
                    }
                }
                if (dropped) {
                    ++m_pendingRevision;
                    emit pendingChanged();
                }
            });
        }
    }
    if (!m_session) {
        if (reportMissing) {
            m_lastRefusal = QStringLiteral("This stick has no edit session open.");
            setErrorMessage(m_lastRefusal);
        }
        return false;
    }
    m_session->setLibraryPaths(rekordboxPath, enginePath);
    if (reportMissing && m_session->writing()) {
        m_lastRefusal = QStringLiteral("A save was writing to the stick.");
        setErrorMessage(m_session->writeRefusalText());
        return false;
    }
    return true;
}

bool TrackEditController::leaving() const
{
    const auto *registry = EditSessionRegistry::instance();
    return m_leavingAfterSave || registry->quitAfterSave() || registry->quitting() || registry->savingAll();
}

void TrackEditController::stageLeftAloneAgain()
{
    // While a save runs, the read after it does this.
    if (m_leftAlone.empty() || (m_session && m_session->writing())) {
        return;
    }
    const std::map<QString, LeftAlone> leftAlone = std::exchange(m_leftAlone, {});
    // No page holds the session: an edit staged now would be nobody's.
    if (!m_session || m_session->refs() == 0 || !m_session->stickPresent() || leaving()) {
        return;
    }
    const QStringList notes = m_session->lastSummary().value(QStringLiteral("notes")).toString().split(QLatin1Char('\n'));
    QStringList replaced;
    QStringList said;
    QStringList settledNotes;
    QStringList settled;
    for (const auto &[id, edit] : leftAlone) {
        const TrackRows rows = m_index.rowsFor(edit.file.toStdString());
        const TrackField field = edit.value.field;
        // Gone from the stick, or listed there in a way Seabass does not
        // write: the save's own note stands.
        if (!rows.refusal().empty()) {
            continue;
        }
        const QString what = field == TrackField::Rating  ? QStringLiteral("rating")
                             : field == TrackField::Genre ? QStringLiteral("genre")
                                                          : QStringLiteral("comment");
        const QString start = edit.name + QStringLiteral(" was left alone: ");
        const QString advice = chooseAnewAdvice();
        const auto note = std::find_if(notes.begin(), notes.end(), [&](const QString &line) {
            return line.startsWith(start) && line.endsWith(advice) && line.contains(QStringLiteral("its ") + what);
        });
        const QString noted = note != notes.end() ? *note : QString();
        // Not staged again: why, instead of that note.
        const auto settle = [&](const QString &line) {
            settledNotes << noted;
            settled << line;
        };
        if (field == TrackField::Rating && !rows.oneLibrary.ratingsReadable) {
            settle(unreadableRatingNote(edit.name));
            continue;
        }
        if (field == TrackField::Genre && genreTooLong(edit.value.text)) {
            settle(genreTooLongNote(edit.name));
            continue;
        }
        if (field == TrackField::Genre && (!rows.rekordbox.genresReadable || !rows.oneLibrary.genresReadable)) {
            settle(unreadableGenreNote(edit.name, rows));
            continue;
        }
        if (heldEverywhere(edit.value, rows)) {
            const bool none = field == TrackField::Rating ? !edit.value.rating : edit.value.text.empty();
            settle(start
                   + (none ? QStringLiteral("the stick has no ") + what + QStringLiteral(" for it, as you chose")
                           : QStringLiteral("the stick has your ") + what + QStringLiteral(" already"))
                   + QStringLiteral(", so there is nothing left to save."));
            continue;
        }
        if (field == TrackField::Comment) {
            if (const QString why = commentNoLongerFits(edit.value.text, m_index.limitFor(rows)); !why.isEmpty()) {
                settle(start + QStringLiteral("its comment changed on the stick after you chose this, and your new one "
                                              "can no longer be written. ") + why);
                continue;
            }
        }
        if (!m_session->stageAgain(std::make_unique<TrackFieldEditChange>(m_rekordboxPath, m_enginePath,
                                                                          edit.file.toStdString(),
                                                                          edit.name.toStdString(), edit.value, rows))) {
            continue;
        }
        m_staged[id] = edit.value;
        m_files[id] = edit.file;
        // A staging of its own, no batch's (R5-S1).
        m_stageSerial[id] = ++m_lastStageSerial;
        m_stagedAgain[id] = stickNowText(field, rows);
        const QString why = !noted.isEmpty()
            ? noted.chopped(advice.size())
            : start + QStringLiteral("its ") + what + QStringLiteral(" changed on the stick after you chose this. ");
        replaced << noted;
        said << why + bothValuesText(edit.value, rows);
    }
    if (!said.isEmpty()) {
        ++m_pendingRevision;
        emit pendingChanged();
    }
    if (!said.isEmpty() || !settled.isEmpty()) {
        emit stagedAgain(replaced + settledNotes, said + settled);
    }
}

void TrackEditController::forgetAll()
{
    m_leftAlone.clear();
    m_stagedAgain.clear();
    // Nothing a batch staged is left to take back (R4-M1).
    m_genreBatches.clear();
    m_stageSerial.clear();
    if (!m_staged.empty()) {
        m_staged.clear();
        m_files.clear();
        ++m_pendingRevision;
        emit pendingChanged();
    }
}

void TrackEditController::setErrorMessage(const QString &message)
{
    if (m_quiet) {
        m_quietMessage = message;
        return;
    }
    if (m_errorMessage != message) {
        m_errorMessage = message;
        emit errorMessageChanged();
    }
}

bool TrackEditController::stage(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                const QString &title, TrackFieldValue value, const TrackRows &rows)
{
    const QString id = trackFieldChangeId(value.field, filePath.toStdString());
    auto change = std::make_unique<TrackFieldEditChange>(rekordboxPath, enginePath, filePath.toStdString(),
                                                         title.toStdString(), value, rows);
    const QString name = change->subject();
    if (!m_session->stage(std::move(change))) {
        // Refused (another instance holds the stick, or another page is
        // editing it): the session says so itself.
        return false;
    }
    // The user's own choice from here on, whichever spelling of the file an
    // earlier one was made under.
    unstage(value.field, filePath, id);
    m_leftAlone.erase(id);
    m_stagedAgain.erase(id);
    m_names[id] = name;
    m_staged[id] = std::move(value);
    m_files[id] = filePath;
    // Which staging of the field this is: a batch names the one it made.
    m_stageSerial[id] = ++m_lastStageSerial;
    ++m_pendingRevision;
    emit pendingChanged();
    return true;
}

void TrackEditController::unstage(TrackField field, const QString &filePath, const QString &but)
{
    const std::string file = filePath.toStdString();
    const QString own = trackFieldChangeId(field, file);
    bool dropped = false;
    // Every entry for the file, the one named `but` aside.
    const auto drop = [&](const QString &id) {
        if (id == but) {
            return;
        }
        m_leftAlone.erase(id);
        m_stagedAgain.erase(id);
        m_files.erase(id);
        if (m_staged.erase(id) == 0) {
            return;
        }
        dropped = true;
        if (m_session && m_session->hasChange(id)) {
            m_session->unstage(id);
        }
    };
    QStringList known;
    for (const auto &[id, value] : m_staged) {
        known << id;
    }
    for (const auto &[id, value] : m_leftAlone) {
        known << id;
    }
    drop(own);
    const auto isIt = [&](const std::string &other) { return sameTrackFile(file, other); };
    for (QString other = stagedUnderAnotherSpelling(known, own, file, isIt); !other.isEmpty();
         other = stagedUnderAnotherSpelling(known, own, file, isIt)) {
        known.removeAll(other);
        drop(other);
    }
    if (dropped) {
        ++m_pendingRevision;
        emit pendingChanged();
    }
}

bool TrackEditController::setRating(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                    const QString &title, int original, int stars)
{
    setErrorMessage({});
    m_lastRefusal.clear();
    if (stars != -1 && (stars < 1 || stars > 5)) {
        setErrorMessage(QStringLiteral("A rating is 1 to 5 stars."));
        return false;
    }
    TrackRows rows;
    CommentLimit limit;
    QString why;
    if (!answer(filePath, rows, limit, why)) {
        m_lastRefusal = why;
        setErrorMessage(m_indexState == IndexState::Failed ? why : why + QStringLiteral(" Try again in a moment."));
        return false;
    }
    if (const std::string refusal = rows.refusal(); !refusal.empty()) {
        setErrorMessage(QStringLiteral("This rating cannot be changed: %1.").arg(QString::fromStdString(refusal)));
        return false;
    }
    // No catalog tells "no stars" from 0, so they are one value here too.
    const int was = original >= 1 && original <= 5 ? original : -1;
    if (stars == was) {
        unstage(TrackField::Rating, filePath);
        return true;
    }
    if (!attachSession(rekordboxPath, enginePath, true)) {
        return false;
    }
    return stage(rekordboxPath, enginePath, filePath, title,
                 TrackFieldValue{TrackField::Rating, stars == -1 ? std::nullopt : std::optional<int>(stars), {}}, rows);
}

QString TrackEditController::rateTrack(const QString &rekordboxPath, const QString &enginePath,
                                       const QString &filePath, const QString &title, int original, int stars)
{
    const QString lastRefusal = m_lastRefusal;
    m_quiet = true;
    m_quietMessage.clear();
    const bool ok = setRating(rekordboxPath, enginePath, filePath, title, original, stars);
    m_quiet = false;
    m_lastRefusal = lastRefusal;
    if (ok) {
        return {};
    }
    // The session says why itself when it refuses a change; say what to do.
    return m_quietMessage.isEmpty() ? QStringLiteral("The rating was not staged. Another page may be editing this stick, "
                                                     "so try again once it has finished.")
                                    : m_quietMessage;
}

bool TrackEditController::setComment(const QString &rekordboxPath, const QString &enginePath,
                                     const QString &filePath, const QString &title, const QString &original,
                                     const QString &text)
{
    setErrorMessage({});
    m_lastRefusal.clear();
    const QString comment = cleanComment(text);
    // The comment shown taken again is no edit, unless the catalogs hold
    // different comments: choosing the one shown then writes it to all of
    // them (#108). Answered from the index when it is there; never a read.
    const bool disagree = m_indexState == IndexState::Ready
                          && m_index.rowsFor(filePath.toStdString()).commentsDisagree();
    if (comment == original && !disagree) {
        unstage(TrackField::Comment, filePath);
        return true;
    }
    // Never a read here: answered from the stick's index.
    TrackRows rows;
    CommentLimit limit;
    QString why;
    if (!answer(filePath, rows, limit, why)) {
        m_lastRefusal = why;
        setErrorMessage(m_indexState == IndexState::Failed ? why : why + QStringLiteral(" Try again in a moment."));
        return false;
    }
    if (const std::string refusal = rows.refusal(); !refusal.empty()) {
        m_lastRefusal = QStringLiteral("This comment cannot be changed: %1.").arg(QString::fromStdString(refusal));
        setErrorMessage(m_lastRefusal);
        return false;
    }
    if (const std::string refused = commentLimitRefusal(comment.toStdString(), limit); !refused.empty()) {
        m_lastRefusal = QStringLiteral("This comment cannot be saved: %1.").arg(QString::fromStdString(refused));
        setErrorMessage(m_lastRefusal);
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath, true)) {
        return false;
    }
    return stage(rekordboxPath, enginePath, filePath, title,
                 TrackFieldValue{TrackField::Comment, std::nullopt, comment.toStdString()}, rows);
}

bool TrackEditController::setGenre(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                   const QString &title, const QString &original, const QString &genre)
{
    setErrorMessage({});
    m_lastRefusal.clear();
    const QString cleaned = cleanComment(genre);
    // As for a comment: the genre shown taken again is no edit, unless the
    // libraries hold different genres (then it writes that one to all).
    const bool disagree = m_indexState == IndexState::Ready
                          && m_index.rowsFor(filePath.toStdString()).genresDisagree();
    if (cleaned == original && !disagree) {
        unstage(TrackField::Genre, filePath);
        return true;
    }
    if (genreTooLong(cleaned.toStdString())) {
        m_lastRefusal = QStringLiteral("A genre can be at most %1 characters long.").arg(MaxGenreLength);
        setErrorMessage(m_lastRefusal);
        return false;
    }
    TrackRows rows;
    CommentLimit limit;
    QString why;
    if (!answer(filePath, rows, limit, why)) {
        m_lastRefusal = why;
        setErrorMessage(m_indexState == IndexState::Failed ? why : why + QStringLiteral(" Try again in a moment."));
        return false;
    }
    if (const std::string refusal = rows.refusal(); !refusal.empty()) {
        m_lastRefusal = QStringLiteral("This genre cannot be changed: %1.").arg(QString::fromStdString(refusal));
        setErrorMessage(m_lastRefusal);
        return false;
    }
    // A genre Seabass cannot read is not written over, by any caller: it is
    // not known what the edit would replace (#370).
    if (!rows.rekordbox.genresReadable || !rows.oneLibrary.genresReadable) {
        m_lastRefusal = unreadableGenreRefusal(rows);
        setErrorMessage(m_lastRefusal);
        return false;
    }
    if (!attachSession(rekordboxPath, enginePath, true)) {
        return false;
    }
    return stage(rekordboxPath, enginePath, filePath, title,
                 TrackFieldValue{TrackField::Genre, std::nullopt, cleaned.toStdString()}, rows);
}

QStringList TrackEditController::genreSuggestions(const QString &typed, int most) const
{
    QStringList starting;
    QStringList holding;
    if (m_indexState != IndexState::Ready || most <= 0) {
        return starting;
    }
    const QString needle = typed.trimmed();
    for (const std::string &name : m_index.genreNames()) {
        const QString genre = QString::fromStdString(name);
        if (genre.startsWith(needle, Qt::CaseInsensitive)) {
            starting << genre;
        } else if (genre.contains(needle, Qt::CaseInsensitive)) {
            holding << genre;
        }
    }
    starting << holding;
    return starting.mid(0, most);
}

QString TrackEditController::genreSpelling(const QString &typed) const
{
    if (m_indexState != IndexState::Ready) {
        return {};
    }
    const std::string text = typed.toStdString();
    QString found;
    for (const std::string &name : m_index.genreNames()) {
        if (!application::sameGenre(name, text)) {
            continue;
        }
        if (!found.isEmpty()) {
            return {};  // two spellings on the stick: neither is offered
        }
        found = QString::fromStdString(name);
    }
    // Blanks at the ends are cleaned at staging: no reason to offer.
    return found == typed.trimmed() ? QString() : found;
}

namespace
{
// Every library listing the file holds exactly `genre` (#370).
bool holdsGenreExactly(const TrackRows &rows, const std::string &genre)
{
    bool listed = false;
    for (const CatalogRows *catalog : {&rows.rekordbox, &rows.oneLibrary, &rows.engine}) {
        if (catalog->state != CatalogRows::State::Listed) {
            continue;
        }
        listed = true;
        for (const std::string &held : catalog->genres) {
            if (held != genre) {
                return false;
            }
        }
    }
    return listed;
}
}  // namespace

namespace
{
// The files of `filePaths` once each: a file named twice, or under two
// spellings of one file (sameTrackFile), counts once (#370 R4-N1/N2).
QStringList onceEach(const QStringList &filePaths)
{
    QStringList once;
    std::map<std::string, std::vector<std::string>> byKey;
    for (const QString &file : filePaths) {
        if (file.isEmpty()) {
            once << file;
            continue;
        }
        const std::string path = file.toStdString();
        auto &spellings = byKey[trackPathKey(path)];
        if (std::any_of(spellings.begin(), spellings.end(),
                        [&](const std::string &other) { return sameTrackFile(path, other); })) {
            continue;
        }
        spellings.push_back(path);
        once << file;
    }
    return once;
}

const QString NoGenreTyped = QStringLiteral(
    "Type the genre to set. Seabass does not take the genre off many tracks at once.");
}  // namespace

quint64 TrackEditController::genreSerialOf(const QString &filePath) const
{
    const auto it = editOf(m_staged, trackFieldChangeId(TrackField::Genre, filePath.toStdString()), filePath.toStdString());
    if (it == m_staged.end()) {
        return 0;
    }
    const auto serial = m_stageSerial.find(it->first);
    return serial == m_stageSerial.end() ? 0 : serial->second;
}

bool TrackEditController::genreBatchOwns(const GenreBatch &batch, const QString &file) const
{
    const auto entry = batch.entries.find(file);
    return entry != batch.entries.end() && entry->second.serial != 0 && genreSerialOf(file) == entry->second.serial;
}

std::optional<QString> TrackEditController::otherGenreBatchOwning(const QString &batch, const QString &file) const
{
    for (const auto &[name, other] : m_genreBatches) {
        if (name != batch && genreBatchOwns(other, file)) {
            return name;
        }
    }
    return std::nullopt;
}

QVariantMap TrackEditController::genreBatchPlan(const QStringList &filePaths, const QString &genre,
                                                bool wholeLibrary) const
{
    const QString cleaned = cleanComment(genre);
    const std::string text = cleaned.toStdString();
    const bool ready = m_indexState == IndexState::Ready;
    const bool tooLong = genreTooLong(text);
    const bool empty = cleaned.isEmpty();
    const QStringList files = onceEach(filePaths);
    int change = 0;
    int already = 0;
    int unreadable = 0;
    int refused = 0;
    QStringList why;
    // The genres the tracks that change hold now, and those every other
    // track keeps (wholeLibrary).
    std::set<std::string> leaving;
    std::set<std::string> staying{text};
    const auto heldBy = [](const TrackRows &rows) {
        std::set<std::string> held;
        for (const CatalogRows *catalog : {&rows.rekordbox, &rows.oneLibrary, &rows.engine}) {
            if (catalog->state == CatalogRows::State::Listed) {
                held.insert(catalog->genres.begin(), catalog->genres.end());
            }
        }
        return held;
    };
    for (const QString &file : files) {
        if (!ready) {
            break;
        }
        const TrackRows rows = file.isEmpty() ? TrackRows{} : m_index.rowsFor(file.toStdString());
        const std::string refusal = file.isEmpty() ? std::string("it has no file on the stick") : rows.refusal();
        const std::set<std::string> held = heldBy(rows);
        if (!refusal.empty()) {
            staying.insert(held.begin(), held.end());
            ++refused;
            const QString reason = QString::fromStdString(refusal);
            if (!why.contains(reason)) {
                why << reason;
            }
            continue;
        }
        if (!rows.rekordbox.genresReadable || !rows.oneLibrary.genresReadable) {
            staying.insert(held.begin(), held.end());
            ++unreadable;
            continue;
        }
        if (hasStagedGenre(file) ? stagedGenre(file) == cleaned : holdsGenreExactly(rows, text)) {
            staying.insert(held.begin(), held.end());
            ++already;
            continue;
        }
        leaving.insert(held.begin(), held.end());
        ++change;
    }
    const bool counted = ready && !tooLong && !empty;
    QStringList said;
    if (!ready) {
        said << (m_indexState == IndexState::Failed ? paneText(m_indexReason)
                                                    : QStringLiteral("Seabass is still reading the stick. Try again in a moment."));
    } else if (empty) {
        said << NoGenreTyped;
    } else if (tooLong) {
        said << QStringLiteral("A genre can be at most %1 characters long. Shorten it to set it.").arg(MaxGenreLength);
    } else if (change == 0) {
        said << QStringLiteral("No track changes.");
    } else {
        said << (change == 1 ? QStringLiteral("1 track gets the genre \u201C%1\u201D.").arg(cleaned)
                             : QStringLiteral("%1 tracks get the genre \u201C%2\u201D.").arg(change).arg(cleaned));
    }
    QStringList gone;
    if (wholeLibrary && counted) {
        for (const std::string &name : leaving) {
            if (!name.empty() && !staying.count(name)) {
                gone << QString::fromStdString(name);
            }
        }
        gone.sort(Qt::CaseInsensitive);
    }
    if (!gone.isEmpty() && change > 0) {
        QStringList named;
        for (const QString &name : gone.mid(0, 5)) {
            named << QStringLiteral("\u201C%1\u201D").arg(name);
        }
        QString list = named.join(QStringLiteral(", "));
        if (gone.size() > 5) {
            list += QStringLiteral(" and %1 more").arg(gone.size() - 5);
        }
        // Of the tracks Browse lists: a row with no file, or one an import
        // still adds, is not asked (R4-N6).
        said << (gone.size() == 1 ? QStringLiteral("1 genre is then on no other track Seabass lists: %1.").arg(list)
                                  : QStringLiteral("%1 genres are then on no other track Seabass lists: %2.")
                                        .arg(gone.size())
                                        .arg(list));
    }
    if (counted && already > 0) {
        said << (already == 1 ? QStringLiteral("1 already has it.") : QStringLiteral("%1 already have it.").arg(already));
    }
    if (counted && unreadable > 0) {
        said << (unreadable == 1
                     ? QStringLiteral("1 is left out: Seabass can't read its genre.")
                     : QStringLiteral("%1 are left out: Seabass can't read their genre.").arg(unreadable))
                    + QStringLiteral(" Set it in rekordbox and export the stick again.");
    }
    if (counted && refused > 0) {
        said << (refused == 1 ? QStringLiteral("1 is left out, as Seabass does not edit it here: %1.")
                              : QStringLiteral("%1 are left out, as Seabass does not edit them here: %2.").arg(refused))
                    .arg(why.mid(0, 2).join(QStringLiteral("; ")));
    }
    QVariantMap plan;
    plan.insert(QStringLiteral("known"), ready);
    plan.insert(QStringLiteral("tracks"), static_cast<int>(files.size()));
    plan.insert(QStringLiteral("change"), change);
    plan.insert(QStringLiteral("already"), already);
    plan.insert(QStringLiteral("unreadable"), unreadable);
    plan.insert(QStringLiteral("refused"), refused);
    plan.insert(QStringLiteral("tooLong"), tooLong);
    plan.insert(QStringLiteral("empty"), empty);
    plan.insert(QStringLiteral("genresGone"), static_cast<int>(gone.size()));
    plan.insert(QStringLiteral("summary"), said.join(QLatin1Char(' ')));
    return plan;
}

int TrackEditController::setGenreForTracks(const QString &rekordboxPath, const QString &enginePath,
                                           const QVariantList &tracks, const QString &genre, const QString &batch)
{
    setErrorMessage({});
    const QString cleaned = cleanComment(genre);
    const std::string text = cleaned.toStdString();
    if (cleaned.isEmpty()) {
        setErrorMessage(NoGenreTyped);
        return 0;
    }
    if (genreTooLong(text)) {
        setErrorMessage(QStringLiteral("A genre can be at most %1 characters long. Shorten it to set it.").arg(MaxGenreLength));
        return 0;
    }
    if (m_indexState != IndexState::Ready) {
        setErrorMessage(m_indexState == IndexState::Failed ? paneText(m_indexReason)
                                                           : QStringLiteral("Seabass is still reading the stick. Try again in a moment."));
        return 0;
    }
    if (!attachSession(rekordboxPath, enginePath, true)) {
        return 0;
    }
    // A batch staged again under the same name replaces the one before.
    unstageGenreBatch(batch);
    QStringList files;
    std::map<QString, QString> titles;
    for (const QVariant &entry : tracks) {
        const QVariantMap track = entry.toMap();
        const QString file = track.value(QStringLiteral("filePath")).toString();
        files << file;
        titles.emplace(file, track.value(QStringLiteral("title")).toString());
    }
    // Kept up to date as each is staged: the page asks genreBatchCount as
    // each stage changes pendingRevision.
    GenreBatch &staged = m_genreBatches[batch];
    staged = GenreBatch{text, rekordboxPath, enginePath, {}};
    int planned = 0;
    int count = 0;
    for (const QString &file : onceEach(files)) {
        if (file.isEmpty()) {
            continue;
        }
        const TrackRows rows = m_index.rowsFor(file.toStdString());
        // As the plan counts them: only the tracks it says change.
        if (!rows.refusal().empty() || !rows.rekordbox.genresReadable || !rows.oneLibrary.genresReadable) {
            continue;
        }
        const bool hadOwn = hasStagedGenre(file);
        const std::optional<QString> other = hadOwn ? otherGenreBatchOwning(batch, file) : std::nullopt;
        if (hadOwn ? stagedGenre(file) == cleaned : holdsGenreExactly(rows, text)) {
            // Another batch staged this genre for it (a track in two
            // playlists): this batch names it too, so taking the other back
            // leaves it staged (R4-S2). Staged by hand, or on the stick
            // already: not this batch's.
            if (other) {
                staged.entries[file] = GenreBatch::Entry{genreSerialOf(file), titles[file], std::nullopt, std::nullopt};
            }
            continue;
        }
        ++planned;
        // What taking this batch back gives the file again: the genre
        // staged under it, by hand or by another batch, which then owns
        // the file again (R5-S2).
        const std::optional<QString> before = hadOwn ? std::optional<QString>(stagedGenre(file)) : std::nullopt;
        if (stage(rekordboxPath, enginePath, file, titles[file], TrackFieldValue{TrackField::Genre, std::nullopt, text},
                  rows)) {
            // Staged as this batch's, the serial that change was given.
            staged.entries[file] = GenreBatch::Entry{genreSerialOf(file), titles[file], before, other};
            ++count;
        }
    }
    if (staged.entries.empty()) {
        m_genreBatches.erase(batch);
    }
    if (count < planned && errorMessage().isEmpty()) {
        setErrorMessage(QStringLiteral("Only %1 of %2 tracks got the genre \u201C%3\u201D: the stick took no more "
                                       "changes. Set the genre again once it has finished.")
                            .arg(count)
                            .arg(planned)
                            .arg(cleaned));
    } else if (count < planned) {
        setErrorMessage(QStringLiteral("Only %1 of %2 tracks got the genre \u201C%3\u201D: %4 Set the genre again "
                                       "once that is resolved.")
                            .arg(count)
                            .arg(planned)
                            .arg(cleaned)
                            .arg(errorMessage()));
    }
    // Asked again by the page: the entries named by another batch too.
    ++m_pendingRevision;
    emit pendingChanged();
    return count;
}

int TrackEditController::genreBatchCount(const QString &batch) const
{
    const auto it = m_genreBatches.find(batch);
    if (it == m_genreBatches.end()) {
        return 0;
    }
    int count = 0;
    for (const auto &[file, entry] : it->second.entries) {
        // One another batch owns too stays when this one is taken back:
        // not counted (R5-N2).
        count += genreBatchOwns(it->second, file) && !otherGenreBatchOwning(batch, file) ? 1 : 0;
    }
    return count;
}

bool TrackEditController::unstageGenreBatch(const QString &batch)
{
    const auto it = m_genreBatches.find(batch);
    if (it == m_genreBatches.end()) {
        return true;
    }
    // A genre typed by hand under the batch is staged again with the
    // stick's rows as read now: never without them (R4-S1).
    if (m_indexState != IndexState::Ready) {
        setErrorMessage(QStringLiteral("The genres were not taken back: %1")
                            .arg(m_indexState == IndexState::Failed
                                     ? paneText(m_indexReason)
                                     : QStringLiteral("Seabass is still reading the stick. Try again in a moment.")));
        readIndex(it->second.rekordboxPath, it->second.enginePath);
        return false;
    }
    const GenreBatch taken = it->second;
    m_genreBatches.erase(it);
    for (const auto &[file, entry] : taken.entries) {
        // Only what is still the batch's own staged change: a genre staged
        // over it since, by hand or by another batch, stays (R4-M1). A
        // batch staged over it gives back what was under this one, as
        // this one would have (R5-S2).
        if (!genreBatchOwns(taken, file)) {
            for (auto &[name, over] : m_genreBatches) {
                const auto above = over.entries.find(file);
                if (above != over.entries.end() && above->second.under == batch) {
                    above->second.before = entry.before;
                    above->second.under = entry.under;
                }
            }
            continue;
        }
        // Another batch names the same change: it stays staged as that
        // one's, which takes over what to give back.
        bool shared = false;
        for (auto &[name, other] : m_genreBatches) {
            if (genreBatchOwns(other, file)) {
                shared = true;
                auto &kept = other.entries[file];
                if (!kept.before) {
                    kept.before = entry.before;
                    kept.under = entry.under;
                }
                break;
            }
        }
        if (shared) {
            continue;
        }
        unstage(TrackField::Genre, file);
        if (entry.before
            && stage(taken.rekordboxPath, taken.enginePath, file, entry.title,
                     TrackFieldValue{TrackField::Genre, std::nullopt, entry.before->toStdString()},
                     m_index.rowsFor(file.toStdString()))
            && entry.under) {
            // The batch under it owns the file again, with what it gives
            // back itself.
            const auto under = m_genreBatches.find(*entry.under);
            if (under != m_genreBatches.end()) {
                const auto own = under->second.entries.find(file);
                if (own != under->second.entries.end()) {
                    own->second.serial = genreSerialOf(file);
                }
            }
        }
    }
    ++m_pendingRevision;
    emit pendingChanged();
    return true;
}

bool TrackEditController::hasStagedGenre(const QString &filePath) const
{
    return editOf(m_staged, trackFieldChangeId(TrackField::Genre, filePath.toStdString()), filePath.toStdString()) != m_staged.end();
}

QString TrackEditController::stagedGenre(const QString &filePath) const
{
    const auto it = editOf(m_staged, trackFieldChangeId(TrackField::Genre, filePath.toStdString()), filePath.toStdString());
    return it != m_staged.end() ? QString::fromStdString(it->second.text) : QString();
}

QString TrackEditController::stickGenreNow(const QString &filePath) const
{
    const auto it = editOf(m_stagedAgain, trackFieldChangeId(TrackField::Genre, filePath.toStdString()), filePath.toStdString());
    return it != m_stagedAgain.end() ? it->second : QString();
}

void TrackEditController::unstageGenre(const QString &filePath)
{
    unstage(TrackField::Genre, filePath);
}

bool TrackEditController::hasStagedRating(const QString &filePath) const
{
    return editOf(m_staged, trackFieldChangeId(TrackField::Rating, filePath.toStdString()), filePath.toStdString()) != m_staged.end();
}

int TrackEditController::stagedRating(const QString &filePath) const
{
    const auto it = editOf(m_staged, trackFieldChangeId(TrackField::Rating, filePath.toStdString()), filePath.toStdString());
    return it != m_staged.end() && it->second.rating ? *it->second.rating : -1;
}

bool TrackEditController::hasStagedComment(const QString &filePath) const
{
    return editOf(m_staged, trackFieldChangeId(TrackField::Comment, filePath.toStdString()), filePath.toStdString()) != m_staged.end();
}

QString TrackEditController::stagedComment(const QString &filePath) const
{
    const auto it = editOf(m_staged, trackFieldChangeId(TrackField::Comment, filePath.toStdString()), filePath.toStdString());
    return it != m_staged.end() ? QString::fromStdString(it->second.text) : QString();
}

QString TrackEditController::stickRatingNow(const QString &filePath) const
{
    const auto it = editOf(m_stagedAgain, trackFieldChangeId(TrackField::Rating, filePath.toStdString()), filePath.toStdString());
    return it != m_stagedAgain.end() ? it->second : QString();
}

QString TrackEditController::stickCommentNow(const QString &filePath) const
{
    const auto it = editOf(m_stagedAgain, trackFieldChangeId(TrackField::Comment, filePath.toStdString()), filePath.toStdString());
    return it != m_stagedAgain.end() ? it->second : QString();
}

void TrackEditController::unstageRating(const QString &filePath)
{
    unstage(TrackField::Rating, filePath);
}

void TrackEditController::unstageComment(const QString &filePath)
{
    unstage(TrackField::Comment, filePath);
}

}  // namespace seabass::gui
