// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/audio/default_output_follower.hpp"

#include <QAudioDevice>
#include <QAudioOutput>
#include <QMediaDevices>
#include <QMediaPlayer>

#include <utility>

namespace seabass::infrastructure::audio
{

DefaultOutputFollower::DefaultOutputFollower(QMediaPlayer *player, QObject *parent)
    : QObject(parent), m_player(player), m_output(player->audioOutput())
{
    // Also emitted when the devices stay and only the default is another.
    auto *devices = new QMediaDevices(this);
    connect(devices, &QMediaDevices::audioOutputsChanged, this, &DefaultOutputFollower::follow);
}

void DefaultOutputFollower::follow()
{
    const QAudioDevice device = QMediaDevices::defaultAudioOutput();
    // No output at all for the moment: wait for the next one.
    if (device.isNull()) {
        m_outputWasLost = true;
        return;
    }
    const bool wasLost = std::exchange(m_outputWasLost, false);
    if (device.id() != m_output->device().id()) {
        m_output->setDevice(device);
    } else if (wasLost) {
        m_player->setAudioOutput(nullptr);
        m_player->setAudioOutput(m_output);
    }
}

}  // namespace seabass::infrastructure::audio
