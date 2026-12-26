// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/default_output_follower.hpp"

#include <QAudioDevice>
#include <QAudioOutput>
#include <QMediaDevices>
#include <QMediaPlayer>

#include <chrono>
#include <utility>

namespace seabass::infrastructure::audio
{

namespace
{
// Playback that is well moves its position many times in this. Too short on
// a very busy machine, it costs a short gap in the sound, no more.
constexpr std::chrono::milliseconds CheckAfter{500};
// Moved once is not enough: what was buffered runs out first.
constexpr int MovesNeeded = 4;
// An output that takes no sound at all is not tried for ever.
constexpr int Tries = 5;
}  // namespace

DefaultOutputFollower::DefaultOutputFollower(QMediaPlayer *player, QObject *parent)
    : QObject(parent), m_player(player), m_output(player->audioOutput())
{
    // Also emitted when the devices stay and only the default is another.
    auto *devices = new QMediaDevices(this);
    connect(devices, &QMediaDevices::audioOutputsChanged, this, &DefaultOutputFollower::follow);
    m_check.setSingleShot(true);
    m_check.setInterval(CheckAfter);
    connect(&m_check, &QTimer::timeout, this, &DefaultOutputFollower::checkItGoesOn);
    // Paused at the change, it is watched once it plays.
    connect(m_player, &QMediaPlayer::playingChanged, this, [this](bool playing) {
        if (playing && m_watching) {
            watch();
        }
    });
}

void DefaultOutputFollower::follow()
{
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    // No output at all for the moment: wait for the next one.
    if (device.isNull()) {
        m_outputWasLost = true;
        m_check.stop();
        return;
    }
    const bool wasLost = std::exchange(m_outputWasLost, false);
    if (device.id() != m_output->device().id()) {
        m_output->setDevice(device);
    } else if (wasLost || !m_player->isPlaying()) {
        // Not playing, there is nothing to watch and no sound to interrupt.
        giveOutputAnew();
    }
    m_watching = true;
    m_triesLeft = Tries;
    m_moves = 0;
    watch();
}

void DefaultOutputFollower::giveOutputAnew()
{
    m_player->setAudioOutput(nullptr);
    m_player->setAudioOutput(m_output);
}

void DefaultOutputFollower::watch()
{
    m_positionAtCheck = m_player->position();
    m_check.start();
}

void DefaultOutputFollower::checkItGoesOn()
{
    if (!m_player->isPlaying()) {
        return;
    }
    if (m_player->position() != m_positionAtCheck) {
        if (++m_moves < MovesNeeded) {
            watch();
        } else {
            m_watching = false;
        }
        return;
    }
    if (m_triesLeft == 0) {
        m_watching = false;
        return;
    }
    --m_triesLeft;
    m_moves = 0;
    // Still loading, it stands still for a reason of its own.
    if (m_player->mediaStatus() == QMediaPlayer::BufferedMedia) {
        giveOutputAnew();
    }
    watch();
}

}  // namespace seabass::infrastructure::audio
