// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/cue_pad_controller.hpp"

#include <QDebug>

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/playback_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_path.hpp"
#include "infrastructure/engine/engine_cue_label.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/media/filesystem_health.hpp"

namespace seabass::gui
{

namespace
{

using domain::CuePoint;
using infrastructure::rekordbox::PadInLists;

constexpr int Pads = 8;
// One place, as far apart as the libraries' own units make it.
constexpr double OnePlaceWithinMs = 1.0;

std::function<void(const QString &)> &readGate()
{
    static std::function<void(const QString &)> gate;
    return gate;
}

CuePadController::ReadOnlyProbe &readOnlyProbe()
{
    static CuePadController::ReadOnlyProbe probe;
    return probe;
}

bool isPad(int pad)
{
    return pad >= 1 && pad <= Pads;
}

QString savingText()
{
    return QStringLiteral("Seabass is saving to the stick. Hot cues can be changed again when it is done.");
}

QString notChanged(int pad, const QString &why)
{
    return QStringLiteral("Hot cue %1 was not changed: ").arg(pad) + why;
}

bool samePlace(const QString &a, const QString &b)
{
    return application::samePath(a.toStdString(), b.toStdString());
}

// samePlace(), but for two files of almost the same name (#479).
bool sameTrack(const QString &a, const QString &b)
{
    return sameTrackFile(a.toStdString(), b.toStdString());
}

bool isUnder(const QString &path, const QString &root)
{
    return !path.isEmpty() && !root.isEmpty() && application::pathIsAtOrUnder(path.toStdString(), root.toStdString());
}

// "1:02.500".
QString placeText(double ms)
{
    const long long whole = std::max(0LL, std::llround(ms));
    return QStringLiteral("%1:%2.%3")
        .arg(whole / 60000)
        .arg(whole / 1000 % 60, 2, 10, QLatin1Char('0'))
        .arg(whole % 1000, 3, 10, QLatin1Char('0'));
}

// The library StickReadError names by its file.
QString libraryNamed(const std::string &catalog)
{
    return formatLabel(catalog.find("Engine") != std::string::npos      ? "engine"
                           : catalog.find("OneLibrary") != std::string::npos ? "onelibrary"
                                                                             : "rekordbox");
}

const std::optional<CuePoint> &cueIn(const PadInLists &lists)
{
    return lists.newer ? lists.newer : lists.older;
}

struct LibraryPad
{
    const char *format;
    const CatalogRows *rows;
    const std::optional<CuePoint> *cue;
};
std::array<LibraryPad, 3> librariesOf(const TrackRows &rows, const PadHeld &held)
{
    return {LibraryPad{"rekordbox", &rows.rekordbox, &cueIn(held.rekordbox)},
            LibraryPad{"onelibrary", &rows.oneLibrary, &cueIn(held.oneLibrary)},
            LibraryPad{"engine", &rows.engine, &held.engine}};
}

// Whether two libraries' cues on the pad have one name, as Engine can keep it.
bool sameName(int pad, const CuePoint &a, const CuePoint &b)
{
    const auto kept = [&](const CuePoint &cue) { return infrastructure::engine::engineCueLabel(cuePadName(pad, cue.comment)); };
    return kept(a) == kept(b);
}

// And one colour. Engine always has one: its own for the pad is none.
bool sameColour(int pad, const LibraryPad &a, const LibraryPad &b)
{
    const auto colourOf = [](const LibraryPad &library) { return QString::fromStdString((*library.cue)->color).toUpper(); };
    const auto isNone = [&](const LibraryPad &library) {
        return !domain::hasColour((*library.cue)->color)
            || (library.format == std::string_view("engine")
                && colourOf(library) == QString::fromStdString(enginePadColour(pad)).toUpper());
    };
    return colourOf(a) == colourOf(b) || (isNone(a) && isNone(b));
}

// A name for a line of the menu, cut where it is long.
QString nameText(int pad, const CuePoint &cue)
{
    constexpr qsizetype Longest = 40;
    QString name = QString::fromStdString(cuePadName(pad, cue.comment));
    if (name.isEmpty()) {
        return QStringLiteral("no name");
    }
    if (name.size() > Longest) {
        name.truncate(name.at(Longest - 2).isHighSurrogate() ? Longest - 2 : Longest - 1);
        name += QChar(0x2026);
    }
    return QStringLiteral("\"%1\"").arg(name);
}

}  // namespace

void CuePadController::setReadGateForTesting(std::function<void(const QString &filePath)> gate)
{
    readGate() = std::move(gate);
}

void CuePadController::setReadOnlyProbeForTesting(ReadOnlyProbe probe)
{
    readOnlyProbe() = std::move(probe);
}

CuePadController::CuePadController(QObject *parent) : QObject(parent) {}

CuePadController::~CuePadController()
{
    // The player lives on, and nobody would take them off it.
    if (m_player && !m_staged.empty()) {
        m_player->setStagedPads(m_player->currentFilePath(), {});
    }
}

QObject *CuePadController::player() const
{
    return m_player;
}

void CuePadController::setPlayer(QObject *player)
{
    auto *controller = qobject_cast<PlaybackController *>(player);
    if (controller == m_player) {
        return;
    }
    if (m_player) {
        disconnect(m_player, nullptr, this, nullptr);
    }
    m_player = controller;
    m_playerReads = false;
    if (m_player) {
        connect(m_player, &PlaybackController::trackChanged, this, [this]() {
            // Loaded afresh it has dropped them; its other side has them still,
            // and says rowReadAgain() for a read under way.
            m_playerReads = m_playerReads && m_player->switchingSide();
            tellPlayer();
        });
        connect(m_player, &PlaybackController::rowReadAgain, this, [this](bool) {
            m_playerReads = false;
            tellPlayer();
        });
    }
    tellPlayer();
    emit playerChanged();
}

QString CuePadController::state() const
{
    switch (m_state) {
    case State::None:
        break;
    case State::Refused:
        return QStringLiteral("refused");
    case State::Reading:
        return QStringLiteral("reading");
    case State::Failed:
        return QStringLiteral("failed");
    case State::Ready:
        return QStringLiteral("ready");
    }
    return QStringLiteral("none");
}

QString CuePadController::unsavedText() const
{
    const int count = unsavedCount();
    return count == 0 ? QString()
        : count == 1  ? QStringLiteral("1 unsaved hot cue change.")
                      : QStringLiteral("%1 unsaved hot cue changes.").arg(count);
}

void CuePadController::openStick(const QString &rekordboxPath, const QString &enginePath)
{
    const bool same = rekordboxPath == m_rekordboxPath && enginePath == m_enginePath;
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    attachSession();
    if (same) {
        return;
    }
    m_index = {};
    m_held.reset();
    m_saved.clear();
    m_leftAlone.clear();
    m_readOnly = false;
    read();
}

void CuePadController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    LibraryEditSession *session = any.isEmpty() ? nullptr : registry->sessionFor(registry->libraryIdForPath(any));
    if (session != m_session) {
        if (m_session) {
            disconnect(m_session, nullptr, this, nullptr);
        }
        m_session = session;
        m_savedFiles.clear();
        m_playerReads = false;
        if (m_session) {
            connect(m_session, &LibraryEditSession::pendingChanged, this, &CuePadController::takeStaged);
            // Before pendingChanged: what the save did with each.
            connect(m_session, &LibraryEditSession::changeApplied, this, [this](const QString &id) {
                const auto at = m_staged.find(id);
                if (at == m_staged.end()) {
                    return;
                }
                const Change change = at->second;
                m_staged.erase(at);
                ++m_pendingRevision;
                if (const QString file = QString::fromStdString(change->filePath()); !m_savedFiles.contains(file)) {
                    m_savedFiles << file;
                }
                if (m_session->lastSkippedIds().contains(id)) {
                    const QString why = change->whyLeftAlone();
                    m_leftAlone[id] = QStringLiteral("Hot cue %1 was left alone: ").arg(change->staged().edit.pad)
                        + (why.isEmpty() ? QStringLiteral("the save could not make the change. Look at the track in Browse "
                                                          "Library, then make the change again.")
                                         : why);
                } else {
                    m_saved[id] = change;
                }
                m_playerReads = m_playerReads
                    || (m_player && !m_player->currentLibraryPath().isEmpty()
                        && samePlace(QString::fromStdString(change->filePath()), m_player->currentFilePath()));
            });
            connect(m_session, &LibraryEditSession::saveFinished, this, [this](const QVariantMap &summary) {
                // Saved or put back or undone: the catalogs may be others now.
                m_index = {};
                read();
                const QStringList files = std::exchange(m_savedFiles, {});
                const bool undone = summary.value(QStringLiteral("undo")).toBool();
                if (undone || !files.isEmpty()) {
                    // Both put other tracks back too, as they were before.
                    const bool more = undone || summary.value(QStringLiteral("putBackFirst")).toBool();
                    emit padsSaved(more ? QStringList() : files);
                }
            });
            connect(m_session, &LibraryEditSession::stateChanged, this, [this]() {
                if (m_session->writing() && m_request.busy()) {
                    // It may meet files half written. Read when the save ends.
                    m_request.cancel();
                }
                emit padsChanged();
            });
            connect(m_session, &LibraryEditSession::stickPresenceChanged, this, [this]() {
                m_index = {};
                m_held.reset();
                read();
            });
        }
    }
    if (m_session) {
        m_session->setLibraryPaths(m_rekordboxPath, m_enginePath);
    }
    takeStaged();
}

void CuePadController::takeStaged()
{
    std::map<QString, Change> staged;
    if (m_session) {
        for (const auto &change : m_session->pendingChanges()) {
            if (auto pad = std::dynamic_pointer_cast<const CuePadChange>(change)) {
                staged.emplace(pad->id(), std::move(pad));
            }
        }
    }
    if (staged != m_staged) {
        m_staged = std::move(staged);
        ++m_pendingRevision;
    }
    tellPlayer();
    emit padsChanged();
}

void CuePadController::tellPlayer()
{
    if (!m_player || !m_player->hasTrack() || m_playerReads) {
        return;
    }
    const QString file = m_player->currentFilePath();
    m_player->setStagedPads(file, stagedPads(file));
}

QVariantList CuePadController::stagedPads(const QString &file) const
{
    QVariantList pads;
    for (int pad = 1; pad <= Pads; ++pad) {
        const Change change = stagedOn(file, pad);
        if (!change) {
            continue;
        }
        const PadEdit edit = change->staged().edit;
        const char *kind = edit.kind == PadEdit::Kind::Set ? "set"
            : edit.kind == PadEdit::Kind::Move             ? "move"
            : edit.kind == PadEdit::Kind::Label            ? "label"
                                                           : "clear";
        QVariantMap map{{QStringLiteral("pad"), pad},
                        {QStringLiteral("kind"), QString::fromLatin1(kind)},
                        {QStringLiteral("positionMs"), edit.positionMs}};
        if (edit.name) {
            map.insert(QStringLiteral("name"), QString::fromStdString(*edit.name));
        }
        if (edit.color) {
            map.insert(QStringLiteral("color"), QString::fromStdString(*edit.color));
        }
        pads << map;
    }
    return pads;
}

void CuePadController::showTrack(const QString &format, const QString &libraryPath, const QString &sourceId,
                                 const QString &filePath, const QString &title, const QString &streamingSource)
{
    const bool same = m_state != State::None && sameTrack(filePath, m_file) && libraryPath == m_libraryPath
        && sourceId == m_sourceId && streamingSource == m_streamingSource;
    // Another side of the track: the same file, the same pads.
    const bool sameFile = m_state != State::None && !filePath.isEmpty() && sameTrack(filePath, m_file);
    if (!sameFile) {
        for (int pad = 1; pad <= Pads; ++pad) {
            const std::string was = m_file.toStdString();
            if (const auto at = editOf(m_leftAlone, CuePadChange::idFor(pad, was), was); at != m_leftAlone.end()) {
                m_leftAlone.erase(at);
            }
        }
        setMessage({});
    }
    m_format = format;
    m_libraryPath = libraryPath;
    m_sourceId = sourceId;
    m_file = filePath;
    m_title = title;
    m_streamingSource = streamingSource;
    if (same || (sameFile && m_state != State::Refused && whyNotHere().isEmpty())) {
        emit padsChanged();
        return;
    }
    m_held.reset();
    m_saved.clear();
    read();
}

void CuePadController::readAgain()
{
    m_index = {};
    read();
}

QString CuePadController::whyNotHere() const
{
    if (!m_streamingSource.isEmpty()) {
        return QStringLiteral("This track is streamed and has no file on the stick, so it cannot have hot cues set here.");
    }
    if (m_sourceId.startsWith(QLatin1String("recording:"))) {
        return QStringLiteral("This is a recording made on a player. No library lists it, so it cannot have hot cues set here.");
    }
    // A row of the stored Metadata Backup names no library.
    if (m_libraryPath.isEmpty() || infrastructure::local::isBrowsedBackupRoot(pathFromQString(stickRootOf(m_libraryPath)))) {
        return QStringLiteral("This is a backup, so it cannot be changed. Open the stick itself to set hot cues.");
    }
    const QString root = stickRootOf(m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath);
    if (root.isEmpty()) {
        return QStringLiteral("Open this track in Browse Library to set hot cues.");
    }
    if (!isUnder(m_libraryPath, root)) {
        return QStringLiteral("This track is on %1. Open that stick in Browse Library to set hot cues.")
            .arg(EditSessionRegistry::instance()->jobStickName(stickRootOf(m_libraryPath)));
    }
    if (!isUnder(m_file, root)) {
        return QStringLiteral("The file of this track is not on the stick, so it cannot have hot cues set here.");
    }
    if (!m_session) {
        return QStringLiteral("Seabass could not tell which stick this is, so hot cues cannot be set. Open the stick again in "
                              "Browse Library.");
    }
    return {};
}

QString CuePadController::whyNotNow() const
{
    if (m_state == State::None) {
        return {};
    }
    if (m_state == State::Refused) {
        return m_refusal;
    }
    if (!m_session || !m_session->stickPresent()) {
        return QStringLiteral("The stick is not plugged in, so hot cues cannot be set. Put it back in. Changes that are not "
                              "saved yet are kept.");
    }
    if (m_session->writing()) {
        return savingText();
    }
    if (m_state == State::Reading) {
        return QStringLiteral("Reading the cue points on the stick...");
    }
    if (m_state == State::Failed) {
        return m_failure;
    }
    if (m_readOnly) {
        return QStringLiteral("This stick is read-only, so nothing can be saved to it. Make it writable, then open it again.");
    }
    // One page's changes at a time: the session would refuse it too, but
    // only after the click.
    if (const QString owner = m_session->editorOwner(); !owner.isEmpty() && owner != QLatin1String("addcue")) {
        return QStringLiteral("Another page has changes for this stick that are not saved yet. Save or discard them there, "
                              "then set hot cues.");
    }
    return {};
}

void CuePadController::read()
{
    m_request.cancel();
    if (m_file.isEmpty() && m_libraryPath.isEmpty() && m_sourceId.isEmpty() && m_streamingSource.isEmpty()) {
        m_state = State::None;
    } else {
        m_refusal = whyNotHere();
        m_state = m_refusal.isEmpty() ? State::Reading : State::Refused;
    }
    // Not from a stick that is gone, nor while a save writes: those say when
    // they are over.
    if (m_state != State::Reading || !m_session->stickPresent() || m_session->writing()) {
        emit padsChanged();
        return;
    }
    const QString root = stickRootOf(m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath);
    m_request.restart(
        m_file, root,
        [rekordbox = m_rekordboxPath, engine = m_enginePath, file = m_file, root, index = m_index, gate = readGate(),
         probe = readOnlyProbe()](application::CancellationToken cancel) {
            if (gate) {
                gate(file);
            }
            Read read;
            const std::string stick = root.toStdString();
            read.readOnly =
                (probe ? probe(stick) : infrastructure::media::mountedReadOnly(stick)).value_or(false);
            try {
                read.index = index.valid() ? index : buildStickPathIndex(rekordbox, engine);
                if (cancel.cancelled()) {
                    return read;
                }
                read.rows = read.index.rowsFor(file.toStdString());
                read.pads = readTrackPads(rekordbox, engine, read.rows);
            } catch (const StickReadError &e) {
                qWarning().noquote() << "hot cue pads: could not read the" << QString::fromStdString(e.catalog()) << "on" << root
                                     << ":" << e.what();
                read.error = QStringLiteral("%1 could not be opened").arg(libraryNamed(e.catalog()));
            } catch (const std::exception &e) {
                qWarning().noquote() << "hot cue pads: could not read" << root << ":" << e.what();
                read.error = QStringLiteral("the stick did not answer");
            }
            if (!read.pads.detail.empty()) {
                qWarning().noquote() << "hot cue pads:" << file << ":" << QString::fromStdString(read.pads.detail);
            }
            return read;
        },
        {[this](Read &&read) { take(std::move(read)); },
         [this](const QString &error) {
             qWarning().noquote() << "hot cue pads: the read ended early:" << error;
             Read read;
             read.error = QStringLiteral("the stick did not answer");
             take(std::move(read));
         },
         {}});
    emit padsChanged();
}

void CuePadController::take(Read &&read)
{
    m_saved.clear();
    m_readOnly = read.readOnly;
    m_rows = std::move(read.rows);
    m_held = std::move(read.pads.held);
    m_index = read.error.isEmpty() ? std::move(read.index) : StickPathIndex();
    m_state = m_held ? State::Ready : State::Failed;
    if (!read.error.isEmpty()) {
        m_failure = QStringLiteral("The cue points on the stick could not be read: %1. Check that the stick is plugged in, then "
                                   "choose Read Again.")
                        .arg(read.error);
    } else if (!m_held) {
        // Damaged, or listed in a way no edit can be made: the reason has what to do.
        m_failure = QStringLiteral("The hot cues of this track cannot be changed: ") + read.pads.why;
    }
    emit padsChanged();
}

CuePadController::Change CuePadController::stagedOn(const QString &file, int pad) const
{
    const auto at = editOf(m_staged, CuePadChange::idFor(pad, file.toStdString()), file.toStdString());
    return at == m_staged.end() ? nullptr : at->second;
}

bool CuePadController::hasUnsaved(const QString &filePath) const
{
    if (m_staged.empty() || filePath.isEmpty()) {
        return false;
    }
    for (int pad = 1; pad <= Pads; ++pad) {
        if (stagedOn(filePath, pad)) {
            return true;
        }
    }
    return false;
}

QVariantList CuePadController::unsavedOn(const QString &filePath) const
{
    QVariantList edits;
    for (int pad = 1; pad <= Pads && hasUnsaved(filePath); ++pad) {
        if (const Change change = stagedOn(filePath, pad)) {
            edits << QVariantMap{{QStringLiteral("pad"), pad}, {QStringLiteral("change"), change->description()}};
        }
    }
    return edits;
}

QStringList CuePadController::leftAloneOn(const QString &filePath) const
{
    QStringList notes;
    for (int pad = 1; pad <= Pads && !m_leftAlone.empty(); ++pad) {
        if (const auto at = editOf(m_leftAlone, CuePadChange::idFor(pad, filePath.toStdString()), filePath.toStdString()); at != m_leftAlone.end()) {
            notes << at->second;
        }
    }
    return notes;
}

QVariantList CuePadController::withUnsaved(const QString &format, const QString &filePath, const QVariantList &cues) const
{
    return hasUnsaved(filePath) ? PlaybackController::layPads(cues, stagedPads(filePath), 0.0, format) : cues;
}

CuePadController::Shown CuePadController::shown(int pad) const
{
    if (!m_held) {
        return {QStringLiteral("unknown"), {}, false};
    }
    const PadHeld &held = (*m_held)[static_cast<std::size_t>(pad - 1)];
    std::optional<CuePoint> cue;
    bool here = false;
    bool engines = false;
    for (const LibraryPad &library : librariesOf(m_rows, held)) {
        if (!*library.cue) {
            continue;
        }
        if ((*library.cue)->isLoop) {
            return {QStringLiteral("loop"), *library.cue, false};
        }
        if (m_format == QLatin1String(library.format)) {
            here = true;
        } else if (cue) {
            continue;
        }
        cue = *library.cue;
        engines = library.cue == &held.engine;
    }
    Change change = stagedOn(pad);
    const bool unsaved = change != nullptr;
    if (const auto saved = editOf(m_saved, CuePadChange::idFor(pad, m_file.toStdString()), m_file.toStdString()); !change && saved != m_saved.end()) {
        change = saved->second;
    }
    // A pad split (#516): the one kept, and the loop on the pad it goes to.
    const auto loopOf = [&](int on) -> std::optional<CuePoint> {
        const std::optional<CueAndLoop> both = cueAndLoopOn((*m_held)[static_cast<std::size_t>(on - 1)]);
        return both ? std::optional(both->loop) : std::nullopt;
    };
    if (const int from = loopComingFrom(pad); from != 0) {
        if (std::optional<CuePoint> loop = loopOf(from)) {
            loop->hotCueNumber = pad;
            return {QStringLiteral("loop"), loop, false};
        }
    }
    if (change && splitsPad(change->staged().edit.kind)) {
        if (change->staged().edit.kind == PadEdit::Kind::KeepLoop) {
            if (const std::optional<CuePoint> loop = loopOf(pad)) {
                return {QStringLiteral("loop"), loop, false};
            }
        }
        change = nullptr;
    }
    if (change) {
        const PadEdit edit = change->staged().edit;
        if (edit.kind == PadEdit::Kind::Clear) {
            return {unsaved ? QStringLiteral("cleared") : QStringLiteral("free"), {}, false};
        }
        if (edit.kind == PadEdit::Kind::Set) {
            cue = CuePoint{};
            cue->kind = CuePoint::Kind::Hot;
            cue->hotCueNumber = pad;
            here = true;
            engines = m_format == QLatin1String("engine");
        }
        if (cue) {
            if (edit.kind != PadEdit::Kind::Label) {
                cue->positionMs = edit.positionMs;
            }
            cue->comment = edit.name.value_or(cue->comment);
            cue->color = edit.color.value_or(cue->color);
            if (cue->color.empty() && engines) {
                cue->color = enginePadColour(pad);
            }
        }
    }
    return {!cue ? QStringLiteral("free") : here ? QStringLiteral("taken") : QStringLiteral("elsewhere"), cue, engines};
}

bool CuePadController::hasOwnColour(int pad, const Shown &is) const
{
    if (!is.cue || !is.engines) {
        return false;
    }
    const Change change = stagedOn(pad);
    if (change && !change->staged().edit.color.value_or(std::string()).empty()) {
        return false;
    }
    return QString::fromStdString(is.cue->color).compare(QString::fromStdString(enginePadColour(pad)), Qt::CaseInsensitive) == 0;
}

QString CuePadController::whyNot(int pad) const
{
    if (!m_held) {
        return {};
    }
    const PadHeld &held = (*m_held)[static_cast<std::size_t>(pad - 1)];
    // Read again with the next edit: no reason to show it now.
    if (mp3TimingChangedSince(held, m_rows)) {
        return {};
    }
    PadEdit any;
    any.pad = pad;
    any.kind = held.any() ? PadEdit::Kind::Clear : PadEdit::Kind::Set;
    const QString why = padEditRefusal(any, held, m_rows);
    return why.isEmpty() ? QString() : QStringLiteral("Hot cue %1 cannot be changed: ").arg(pad) + why;
}

int CuePadController::loopComingFrom(int pad) const
{
    for (int other = 1; other <= Pads; ++other) {
        const Change change = other == pad ? nullptr : stagedOn(other);
        if (change && change->staged().edit.kind == PadEdit::Kind::MoveLoop && change->staged().edit.toPad == pad) {
            return other;
        }
    }
    return 0;
}

int CuePadController::loopTo(int pad) const
{
    if (!m_held) {
        return 0;
    }
    std::vector<int> taken;
    for (int other = 1; other <= Pads; ++other) {
        // An Add Cue waiting there would leave the loop alone at the save.
        if (other != pad
            && (stagedOn(other) || loopComingFrom(other) != 0
                || (m_session && addCueStagedOn(m_session->pendingIds(), other, m_rows, m_rekordboxPath, m_enginePath)))) {
            taken.push_back(other);
        }
    }
    return firstFreePad(*m_held, pad, taken);
}

namespace
{

// "pad 3", "pads 2, 3 or 5".
QString padsWords(const QList<int> &pads)
{
    QStringList numbers;
    for (const int pad : pads) {
        numbers << QString::number(pad);
    }
    if (numbers.size() == 1) {
        return QStringLiteral("pad ") + numbers.front();
    }
    const QString last = numbers.takeLast();
    return QStringLiteral("pads %1 or %2").arg(numbers.join(QStringLiteral(", ")), last);
}

}  // namespace

QString CuePadController::noFreePadText(int pad) const
{
    QList<int> here;
    QList<int> waiting;
    QList<int> engineLoops;
    QList<int> tableRows;
    QList<int> elsewhere;
    for (int other = 1; other <= Pads; ++other) {
        if (other == pad || !m_held) {
            continue;
        }
        const PadHeld &held = (*m_held)[static_cast<std::size_t>(other - 1)];
        PadEdit clear;
        clear.kind = PadEdit::Kind::Clear;
        clear.pad = other;
        if (stagedOn(other) || loopComingFrom(other) != 0
            || (m_session && addCueStagedOn(m_session->pendingIds(), other, m_rows, m_rekordboxPath, m_enginePath))) {
            waiting << other;
        } else if (held.any() && padEditRefusal(clear, held, m_rows).isEmpty()) {
            here << other;
        } else if (held.any()) {
            elsewhere << other;
        } else if (held.engineLoop) {
            engineLoops << other;
        } else if (held.inOneLibraryTable) {
            tableRows << other;
        }
    }
    QStringList text{QStringLiteral("The loop cannot go to another pad: every other pad holds a cue point in one library at "
                                    "least.")};
    if (!here.isEmpty()) {
        text << QStringLiteral("To free one, clear the hot cue on %1 here.").arg(padsWords(here));
    }
    if (!waiting.isEmpty()) {
        text << QStringLiteral("%1 %2 a change not saved yet: save it first.")
                    .arg(padsWords(waiting).replace(0, 1, QLatin1Char('P')), waiting.size() == 1 ? QStringLiteral("has") : QStringLiteral("have"));
    }
    if (!elsewhere.isEmpty()) {
        text << QStringLiteral("%1 %2 a loop or a cue point Seabass does not change here: clear it in rekordbox and export "
                               "the track again.")
                    .arg(padsWords(elsewhere).replace(0, 1, QLatin1Char('P')), elsewhere.size() == 1 ? QStringLiteral("holds") : QStringLiteral("hold"));
    }
    if (!engineLoops.isEmpty()) {
        text << QStringLiteral("%1 %2 only a loop in Engine DJ: clear it on the player or in Engine DJ.")
                    .arg(padsWords(engineLoops).replace(0, 1, QLatin1Char('P')), engineLoops.size() == 1 ? QStringLiteral("holds") : QStringLiteral("hold"));
    }
    if (!tableRows.isEmpty()) {
        text << QStringLiteral("%1 %2 a cue point only in OneLibrary's cue table: export the track again from rekordbox.")
                    .arg(padsWords(tableRows).replace(0, 1, QLatin1Char('P')), tableRows.size() == 1 ? QStringLiteral("has") : QStringLiteral("have"));
    }
    text << QStringLiteral("Or keep one of the two.");
    return text.join(QLatin1Char(' '));
}

QVariantMap CuePadController::padMap(int pad) const
{
    const Shown is = shown(pad);
    const Change change = stagedOn(pad);
    const QString refusal = whyNot(pad);
    const auto leftAlone = editOf(m_leftAlone, CuePadChange::idFor(pad, m_file.toStdString()), m_file.toStdString());

    QStringList libraries;
    bool differs = false;
    if (m_held) {
        const PadHeld &held = (*m_held)[static_cast<std::size_t>(pad - 1)];
        std::optional<double> first;
        bool lacking = false;
        // Set in Every Library writes the name and colour too: what the
        // libraries have apart is said, though it offers nothing.
        bool namesDiffer = false;
        bool coloursDiffer = false;
        bool named = false;
        const std::array<LibraryPad, 3> all = librariesOf(m_rows, held);
        for (std::size_t i = 0; i < all.size(); ++i) {
            const std::optional<CuePoint> &cue = *all[i].cue;
            named = named || (cue && !cuePadName(pad, cue->comment).empty());
            for (std::size_t j = i + 1; cue && j < all.size(); ++j) {
                if (*all[j].cue) {
                    namesDiffer = namesDiffer || !sameName(pad, *cue, **all[j].cue);
                    coloursDiffer = coloursDiffer || !sameColour(pad, all[i], all[j]);
                }
            }
        }
        const bool sayNames = named && (namesDiffer || coloursDiffer);
        for (const LibraryPad &library : all) {
            const QString name = formatLabel(library.format);
            const std::optional<CuePoint> &cue = *library.cue;
            if (library.rows->state == CatalogRows::State::NotListed) {
                libraries << QStringLiteral("Not in %1").arg(name);
            }
            if (library.rows->state != CatalogRows::State::Listed) {
                continue;
            }
            libraries << (!cue          ? QStringLiteral("%1: no cue").arg(name)
                              : cue->isLoop ? QStringLiteral("%1: loop at %2").arg(name, placeText(cue->positionMs))
                                            : QStringLiteral("%1: %2").arg(name, placeText(cue->positionMs)));
            if (cue && sayNames) {
                libraries.last() += QStringLiteral(", ") + nameText(pad, *cue);
            }
            // Engine keeps a loop beside the pad's cue (#516).
            if (library.format == "engine" && held.engineLoop) {
                libraries.last() += QStringLiteral(", loop at ") + placeText(held.engineLoop->positionMs);
            }
            lacking = lacking || !cue;
            if (cue) {
                differs = differs || std::abs(first.value_or(cue->positionMs) - cue->positionMs) > OnePlaceWithinMs;
                first = first.value_or(cue->positionMs);
            }
        }
        if (coloursDiffer) {
            libraries << QStringLiteral("The colour is not the same in every library.");
        }
        differs = first && (differs || lacking) && is.state != QLatin1String("loop")
            && (!change || change->staged().edit.kind == PadEdit::Kind::Label || change->staged().edit.kind == PadEdit::Kind::Move);
    }
    // A hot cue and a loop on the pad (#516), and what can become of them:
    // each choice with why it is not offered, empty where it is.
    const std::optional<CueAndLoop> both = m_held ? cueAndLoopOn((*m_held)[static_cast<std::size_t>(pad - 1)]) : std::nullopt;
    const int to = both ? loopTo(pad) : 0;
    const auto choiceRefusal = [&](PadEdit::Kind kind) {
        if (!both || (kind == PadEdit::Kind::MoveLoop && to == 0)) {
            return QString();
        }
        PadEdit edit;
        edit.kind = kind;
        edit.pad = pad;
        edit.toPad = to;
        return padEditRefusal(edit, (*m_held)[static_cast<std::size_t>(pad - 1)], m_rows);
    };
    const int from = loopComingFrom(pad);
    const QString id = CuePadChange::idFor(pad, m_file.toStdString());
    // A cue only staged: taking it back leaves none.
    const bool isNew = change && change->staged().edit.kind == PadEdit::Kind::Set && m_held
        && !(*m_held)[static_cast<std::size_t>(pad - 1)].any() && editOf(m_saved, id, m_file.toStdString()) == m_saved.end();
    return {{QStringLiteral("pad"), pad},
            {QStringLiteral("state"), is.state},
            {QStringLiteral("name"), is.cue ? QString::fromStdString(cuePadName(pad, is.cue->comment)) : QString()},
            {QStringLiteral("color"),
             is.cue && domain::hasColour(is.cue->color) ? QString::fromStdString(is.cue->color) : QString()},
            {QStringLiteral("defaultColor"), QString::fromStdString(enginePadColour(pad))},
            {QStringLiteral("ownColor"), hasOwnColour(pad, is)},
            {QStringLiteral("positionMs"), is.cue ? is.cue->positionMs : -1.0},
            {QStringLiteral("unsaved"), change != nullptr},
            {QStringLiteral("change"), change ? change->description() : QString()},
            {QStringLiteral("isNew"), isNew},
            {QStringLiteral("libraries"), libraries},
            {QStringLiteral("differs"), differs},
            {QStringLiteral("canEdit"), canEdit() && refusal.isEmpty() && from == 0},
            {QStringLiteral("refusal"), from != 0 ? QStringLiteral("Hot cue %1 cannot be changed now: the loop of pad %2 goes "
                                                                    "here at the next save. Save first, or take that change "
                                                                    "back.")
                                                         .arg(pad)
                                                         .arg(from)
                                                   : refusal},
            {QStringLiteral("pair"), both.has_value()},
            {QStringLiteral("pairText"), both ? pairWords(pad, *both) : QString()},
            {QStringLiteral("canSplit"), both && canEdit() && !change},
            {QStringLiteral("loopTo"), to},
            {QStringLiteral("moveLoopRefusal"), choiceRefusal(PadEdit::Kind::MoveLoop)},
            {QStringLiteral("keepHotRefusal"), choiceRefusal(PadEdit::Kind::KeepHot)},
            {QStringLiteral("keepLoopRefusal"), choiceRefusal(PadEdit::Kind::KeepLoop)},
            {QStringLiteral("noFreeText"), both && to == 0 ? noFreePadText(pad) : QString()},
            {QStringLiteral("leftAlone"), leftAlone == m_leftAlone.end() ? QString() : leftAlone->second}};
}

QVariantList CuePadController::pads() const
{
    QVariantList pads;
    for (int pad = 1; pad <= Pads; ++pad) {
        pads << padMap(pad);
    }
    return pads;
}

void CuePadController::setMessage(const QString &message)
{
    if (m_message != message) {
        m_message = message;
        emit messageChanged();
    }
}

bool CuePadController::refuse(const QString &why)
{
    setMessage(why);
    return false;
}

std::optional<double> CuePadController::placeAt(double playerMs, QString &why) const
{
    if (!m_player || !m_player->hasTrack() || !sameTrack(m_player->currentFilePath(), m_file)) {
        why = QStringLiteral("The player does not have this track loaded, so Seabass does not know the place. Play the track, "
                             "then set the hot cue.");
        return std::nullopt;
    }
    const QVariant at = m_player->cuePositionAt(playerMs);
    if (!at.isValid()) {
        why = QStringLiteral("Seabass could not read where this MP3 starts, so it does not know the exact place for a cue. "
                             "The file may be damaged. Replace it with a good copy, then play another track and this one again.");
        return std::nullopt;
    }
    return at.toDouble();
}

bool CuePadController::stage(const PadEdit &edit)
{
    if (!isPad(edit.pad)) {
        return refuse(QStringLiteral("A player has hot cues 1 to %1. Choose one of them.").arg(Pads));
    }
    if (m_state == State::None) {
        return refuse(QStringLiteral("No track is open. Choose one, then set the hot cue."));
    }
    if (const QString why = whyNotNow(); !why.isEmpty()) {
        return refuse(why);
    }
    const int pad = edit.pad;
    const PadHeld held = (*m_held)[static_cast<std::size_t>(pad - 1)];
    if (mp3TimingChangedSince(held, m_rows)) {
        read();
        return refuse(notChanged(pad, QStringLiteral("the correction of MP3 cue timing was switched in Preferences, so Seabass is "
                                                     "reading the cue points on the stick again. Make the change again in a "
                                                     "moment.")));
    }
    const Change before = stagedOn(pad);
    if (before && mp3TimingChangedSince(before->staged().held, before->staged().rows)) {
        return refuse(notChanged(pad, QStringLiteral("it has a change that is not saved yet, made before the correction of MP3 "
                                                     "cue timing was switched in Preferences. Take that change back, then make "
                                                     "this one.")));
    }
    if (addCueStagedOn(m_session->pendingIds(), pad, m_rows, m_rekordboxPath, m_enginePath)) {
        return refuse(notChanged(pad, QStringLiteral("a cue added to it with Add Cue is not saved yet. Save it or take it back, "
                                                     "then make the change again.")));
    }
    if (const int from = loopComingFrom(pad); from != 0) {
        return refuse(notChanged(pad, QStringLiteral("the loop of pad %1 goes here at the next save. Save first, or take that "
                                                     "change back.")
                                          .arg(from)));
    }
    // A pad split stands alone: it is made on the pad as the stick has it.
    if (before && (splitsPad(edit.kind) || splitsPad(before->staged().edit.kind))) {
        return refuse(notChanged(pad, QStringLiteral("it has a change that is not saved yet. Save it or take it back, then "
                                                     "make this one.")));
    }
    if (edit.kind == PadEdit::Kind::MoveLoop && (edit.toPad == 0 || edit.toPad != loopTo(pad))) {
        return refuse(notChanged(pad, QStringLiteral("no other pad is free in every library for its loop. Keep one of the two, "
                                                     "or clear another pad first.")));
    }
    // Merged, the cleared pad would stay cleared and nothing be said.
    if (before && before->staged().edit.kind == PadEdit::Kind::Clear
        && (edit.kind == PadEdit::Kind::Move || edit.kind == PadEdit::Kind::Label)) {
        return refuse(notChanged(pad, QStringLiteral("it is cleared and not saved yet, so there is no cue to change. Set a new "
                                                     "one there, or take the change back.")));
    }
    const StagedPad then{asWritten(edit), m_rows, held};
    const std::optional<StagedPad> merged = mergePadEdits(before ? std::optional(before->staged()) : std::nullopt, then);
    if (merged || !before) {
        const StagedPad &asked = merged ? *merged : then;
        if (const QString why = padEditRefusal(asked.edit, asked.held, asked.rows); !why.isEmpty()) {
            return refuse(notChanged(pad, why));
        }
    }
    const QString id = CuePadChange::idFor(pad, m_file.toStdString());
    m_playerReads = false;
    if (merged) {
        if (!m_session->stage(std::make_unique<CuePadChange>(m_rekordboxPath, m_enginePath, m_file.toStdString(),
                                                             m_title.toStdString(), merged->edit, merged->rows, merged->held))) {
            // The session said why to the page, if it had more to say.
            return refuse(notChanged(pad, QStringLiteral("the stick could not be opened for changes. Another Seabass window may be "
                                                         "using it. Try again when that one is done.")));
        }
        // Made under another spelling of the file, and part of this one now.
        if (before && before->id() != id) {
            m_session->unstage(before->id());
        }
    } else if (before) {
        m_session->unstage(before->id());
    }
    m_leftAlone.erase(id);
    setMessage({});
    emit padsChanged();
    return true;
}

bool CuePadController::setAt(int pad, double playerMs)
{
    PadEdit edit{PadEdit::Kind::Set, pad, 0.0, {}, {}};
    if (canEdit()) {
        QString why;
        const std::optional<double> at = placeAt(playerMs, why);
        if (!at) {
            return refuse(why);
        }
        edit.positionMs = *at;
    }
    return stage(edit);
}

bool CuePadController::moveTo(int pad, double playerMs)
{
    PadEdit edit{PadEdit::Kind::Move, pad, 0.0, {}, {}};
    if (canEdit()) {
        QString why;
        const std::optional<double> at = placeAt(playerMs, why);
        if (!at) {
            return refuse(why);
        }
        edit.positionMs = *at;
    }
    return stage(edit);
}

bool CuePadController::clear(int pad)
{
    return stage({PadEdit::Kind::Clear, pad, 0.0, {}, {}});
}

bool CuePadController::rename(int pad, const QString &name)
{
    return stage({PadEdit::Kind::Label, pad, 0.0, name.toStdString(), {}});
}

bool CuePadController::recolor(int pad, const QString &color)
{
    return stage({PadEdit::Kind::Label, pad, 0.0, {}, color.toStdString()});
}

bool CuePadController::label(int pad, const QString &name, const QString &color)
{
    return stage({PadEdit::Kind::Label, pad, 0.0, name.toStdString(), color.toStdString()});
}

bool CuePadController::setInEveryLibrary(int pad)
{
    PadEdit edit{PadEdit::Kind::Set, pad, 0.0, {}, {}};
    if (isPad(pad) && canEdit()) {
        const Shown is = shown(pad);
        if (!is.cue) {
            return refuse(notChanged(pad, QStringLiteral("there is no cue on it to set in every library. Set one first.")));
        }
        edit.positionMs = std::round(is.cue->positionMs);
        edit.name = is.cue->comment;
        // Engine's own colour for the pad is what a cue without one gets there.
        edit.color = hasOwnColour(pad, is) ? std::string() : is.cue->color;
    }
    return stage(edit);
}

bool CuePadController::moveLoop(int pad)
{
    PadEdit edit{PadEdit::Kind::MoveLoop, pad, 0.0, {}, {}};
    edit.toPad = isPad(pad) ? loopTo(pad) : 0;
    return stage(edit);
}

bool CuePadController::keepHotCue(int pad)
{
    return stage({PadEdit::Kind::KeepHot, pad, 0.0, {}, {}});
}

bool CuePadController::keepLoop(int pad)
{
    return stage({PadEdit::Kind::KeepLoop, pad, 0.0, {}, {}});
}

bool CuePadController::takeBackOn(const QString &filePath, int pad)
{
    const Change change = isPad(pad) ? stagedOn(filePath, pad) : nullptr;
    if (!change || !m_session) {
        return refuse(QStringLiteral("There is no unsaved change of this hot cue to take back."));
    }
    if (m_session->writing()) {
        return refuse(savingText());
    }
    m_playerReads = false;
    m_session->unstage(change->id());
    setMessage({});
    return true;
}

}  // namespace seabass::gui
