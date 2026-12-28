// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "mpris_service.hpp"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>

#include "playback_controller.hpp"

namespace seabass::gui
{

namespace
{
const QString kObjectPath = QStringLiteral("/org/mpris/MediaPlayer2");
const QString kPlayerInterface = QStringLiteral("org.mpris.MediaPlayer2.Player");
// MPRIS wants every track named by an object path, and a new one for
// every track: a client's SetPosition names the track it means, and with
// one fixed path a request meant for the last track was taken for this one.
const QString kTrackPathPrefix = QStringLiteral("/org/kde/seabass/track/");
const QString kNoTrackPath = QStringLiteral("/org/mpris/MediaPlayer2/TrackList/NoTrack");
}  // namespace

MprisService::MprisService(PlaybackController *controller) : QObject(controller), m_controller(controller)
{
    new MprisRootAdaptor(this);
    auto *player = new MprisPlayerAdaptor(this, controller);

    // Adaptor properties do not announce themselves: a desktop applet
    // only redraws on org.freedesktop.DBus.Properties.PropertiesChanged.
    const auto statusChanged = [this, player] {
        announce(kPlayerInterface, {{QStringLiteral("PlaybackStatus"), player->playbackStatus()}});
    };
    connect(controller, &PlaybackController::playingChanged, this, statusChanged);
    connect(controller, &PlaybackController::playWhenExtractedChanged, this, statusChanged);
    // A browsed backup's track stands still until its audio is extracted,
    // while the applet counts on: it is told where the track is.
    connect(controller, &PlaybackController::extractingAudioChanged, player, [controller, player] {
        if (!controller->extractingAudio()) {
            emit player->Seeked(player->position());
        }
    });
    const auto trackChanged = [this, player] {
        announce(kPlayerInterface, {{QStringLiteral("Metadata"), player->metadata()},
                                    {QStringLiteral("PlaybackStatus"), player->playbackStatus()},
                                    {QStringLiteral("CanPlay"), player->hasTrack()},
                                    {QStringLiteral("CanPause"), player->hasTrack()},
                                    {QStringLiteral("CanSeek"), player->hasTrack()}});
    };
    connect(controller, &PlaybackController::trackChanged, this, [controller, player, trackChanged] {
        // The other library's side of the same audio, playing on: with a
        // new id the applet would start its position from 0 (#397).
        if (!controller->switchingSide()) {
            player->newTrack();
        }
        trackChanged();
    });
    // Every jump, whoever asked for it: the desktop's applet works the
    // position out by itself between these, and a seek it is not told of
    // leaves its slider wrong until the next pause.
    connect(controller, &PlaybackController::seeked, player,
            [player](qint64 positionMs) { emit player->Seeked(positionMs * 1000); });
    // The length is only known once the file is open, after trackChanged.
    // So is the cover of a folder's track.
    for (const auto told : {&PlaybackController::durationChanged, &PlaybackController::artworkFileChanged}) {
        connect(controller, told, this,
                [this, player] { announce(kPlayerInterface, {{QStringLiteral("Metadata"), player->metadata()}}); });
    }
    connect(controller, &PlaybackController::queueChanged, this, [this, player] {
        announce(kPlayerInterface, {{QStringLiteral("CanGoNext"), player->canGoNext()},
                                    {QStringLiteral("CanGoPrevious"), player->canGoPrevious()}});
    });
    connect(controller, &PlaybackController::volumeChanged, this,
            [this, player] { announce(kPlayerInterface, {{QStringLiteral("Volume"), player->volume()}}); });
}

MprisService::~MprisService()
{
    if (!m_serviceName.isEmpty()) {
        QDBusConnection::sessionBus().unregisterObject(kObjectPath);
        QDBusConnection::sessionBus().unregisterService(m_serviceName);
    }
}

bool MprisService::start()
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return false;
    }
    if (!bus.registerObject(kObjectPath, this, QDBusConnection::ExportAdaptors)) {
        return false;
    }
    // The plain name for the one Seabass a user normally runs; the form
    // the spec gives for a second instance of the same player otherwise.
    const QStringList names = {
        QStringLiteral("org.mpris.MediaPlayer2.seabass"),
        QStringLiteral("org.mpris.MediaPlayer2.seabass.instance%1").arg(QCoreApplication::applicationPid()),
    };
    for (const QString &name : names) {
        if (bus.registerService(name)) {
            m_serviceName = name;
            return true;
        }
    }
    bus.unregisterObject(kObjectPath);
    return false;
}

void MprisService::announce(const QString &interface, const QVariantMap &changed)
{
    if (m_serviceName.isEmpty()) {
        return;
    }
    QDBusMessage signal = QDBusMessage::createSignal(kObjectPath, QStringLiteral("org.freedesktop.DBus.Properties"),
                                                     QStringLiteral("PropertiesChanged"));
    signal << interface << changed << QStringList();
    QDBusConnection::sessionBus().send(signal);
}

MprisPlayerAdaptor::MprisPlayerAdaptor(QObject *parent, PlaybackController *controller)
    : QDBusAbstractAdaptor(parent), m_controller(controller)
{
}

QString MprisPlayerAdaptor::playbackStatus() const
{
    if (!m_controller->hasTrack()) {
        return QStringLiteral("Stopped");
    }
    return m_controller->playing() || m_controller->playWhenExtracted() ? QStringLiteral("Playing") : QStringLiteral("Paused");
}

QVariantMap MprisPlayerAdaptor::metadata() const
{
    QVariantMap map;
    if (!m_controller->hasTrack()) {
        map.insert(QStringLiteral("mpris:trackid"), QVariant::fromValue(QDBusObjectPath(kNoTrackPath)));
        return map;
    }
    map.insert(QStringLiteral("mpris:trackid"), QVariant::fromValue(QDBusObjectPath(trackPath())));
    map.insert(QStringLiteral("xesam:title"), m_controller->title());
    // A list: MPRIS has it that a track can have several artists.
    map.insert(QStringLiteral("xesam:artist"), QStringList{m_controller->artist()});
    if (m_controller->duration() > 0) {
        map.insert(QStringLiteral("mpris:length"), static_cast<qlonglong>(m_controller->duration()) * 1000);
    }
    if (!m_controller->artworkFile().isEmpty()) {
        map.insert(QStringLiteral("mpris:artUrl"), m_controller->artworkFile());
    }
    return map;
}

QString MprisPlayerAdaptor::trackPath() const
{
    return kTrackPathPrefix + QString::number(m_trackNumber);
}

double MprisPlayerAdaptor::volume() const { return m_controller->volume(); }
void MprisPlayerAdaptor::setVolume(double volume) { m_controller->setVolume(volume); }
qlonglong MprisPlayerAdaptor::position() const { return static_cast<qlonglong>(m_controller->position()) * 1000; }
bool MprisPlayerAdaptor::canGoNext() const { return m_controller->hasNext(); }
bool MprisPlayerAdaptor::canGoPrevious() const { return m_controller->hasPrevious(); }
bool MprisPlayerAdaptor::hasTrack() const { return m_controller->hasTrack(); }

void MprisPlayerAdaptor::Next() { m_controller->next(); }
void MprisPlayerAdaptor::Previous() { m_controller->previous(); }
void MprisPlayerAdaptor::Pause() { m_controller->pause(); }
void MprisPlayerAdaptor::PlayPause() { m_controller->togglePlay(); }
void MprisPlayerAdaptor::Stop() { m_controller->stop(); }
void MprisPlayerAdaptor::Play() { m_controller->play(); }

void MprisPlayerAdaptor::Seek(qlonglong offsetMicroseconds)
{
    if (!m_controller->hasTrack()) {
        return;
    }
    const qint64 target = qBound<qint64>(0, m_controller->position() + offsetMicroseconds / 1000,
                                         qMax<qint64>(0, m_controller->duration() - 1));
    qCInfo(lcPlayback) << "seek asked over MPRIS by" << offsetMicroseconds / 1000 << "ms";
    m_controller->seek(target);   // which announces Seeked, as every seek does
}

void MprisPlayerAdaptor::SetPosition(const QDBusObjectPath &trackId, qlonglong positionMicroseconds)
{
    // For another track than the one loaded, or past its end, the spec
    // says to do nothing: the caller's idea of what is playing is stale.
    const qint64 target = positionMicroseconds / 1000;
    if (!m_controller->hasTrack() || trackId.path() != trackPath() || target < 0 || target > m_controller->duration()) {
        return;
    }
    qCInfo(lcPlayback) << "position set over MPRIS" << target;
    m_controller->seek(target);
}

}  // namespace seabass::gui
